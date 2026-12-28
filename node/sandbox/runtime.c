/* The part of the sandbox that cannot be written in Blood: loading a translated module, recovering
 * from its faults, and interrupting it. See sandbox.blood for the whole picture.
 *
 * Everything the module can reach is in `struct cytra_host`. Its arguments come from hostile code:
 * check them here. A thread runs module code only while `inside` is set, and only then may a signal
 * jump out of it, so no jump ever skips over a lock of the C library or a Blood frame. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include "abi.h"

/* A 32-bit address plus a 32-bit offset cannot leave this range, which is reserved without access.
 * The page at the end is for the width of the access itself. */
#define RESERVED ((8ull << 30) + 65536)
#define MAX_MEMORY (128ull << 20)
/* One host call with its arguments. */
#define MAX_FRAME (MAX_MEMORY + 64)
#define FLUSH_AT (1u << 20)
#define ALT_STACK 65536
/* What a host call may use of the stack, so that it cannot be made to run out inside one. */
#define HOST_STACK 131072
/* Buffers above this size are not kept for the next event. */
#define KEEP (1u << 20)
#define MAX_TABLES 4

/* Why a run stopped; sandbox.blood names them. 1 to 31 are the module's own traps. */
enum { ANSWERED = 0, REFUSED = -1, LANE_BROKE = -2, OUT_OF_BOUNDS = 1, STACK_FULL = 9, INTERRUPTED = 32, BAD_CALL = 33, NO_ANSWER = 34, NO_MEMORY = 35 };

struct buffer { uint8_t *data; size_t len, cap; };

struct cytra_instance {
    void *module;
    uint8_t *memory;
    uint64_t size;
    uint64_t app;
    /* The module's tables, as long as none has grown. */
    struct { void *data; uint64_t size; } tables[MAX_TABLES];
    int table_count, table_grown;
    /* Whether it has used the host. */
    int spoke;
    /* What `renew` needs beside the image: the module's state and then its tables, as they were when
     * it was new. NULL if it cannot be renewed. */
    uint8_t *fresh;
};

struct cytra_lane {
    int fd;
    pthread_t thread;
    struct cytra_instance *current;
    volatile sig_atomic_t inside;
    sigjmp_buf stop;
    /* The number of the running event, when it has had its time in ms (0 when none runs), and the
     * last event that was found to be late. */
    _Atomic int64_t event, until, late;
    uintptr_t stack_low;
    void *alt;
    stack_t old_alt;
    /* What goes to the node, what came from it, and what `take` hands out next. */
    struct buffer tx, rx, answer;
    /* A new instance for the next event that has no actor. */
    struct cytra_instance *spare;
    const uint8_t *next;
    size_t next_len;
    int answered;
    struct cytra_lane *link;
};

static const struct cytra_module *module;
static uint8_t oneway[256], allowed[256], done_ok, done_err, reply_ok;
static int64_t time_limit;
static int pagemap = -1;
static struct sigaction old_segv, old_bus;
static pthread_mutex_t lanes_lock = PTHREAD_MUTEX_INITIALIZER;
static struct cytra_lane *lanes;
static _Thread_local struct cytra_lane *lane;

static int64_t clock_ms(clockid_t c) {
    struct timespec t;
    clock_gettime(c, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ---- Leaving and entering module code ---- */

static _Noreturn void stop(int why) {
    lane->inside = 0;
    siglongjmp(lane->stop, why);
}

static int is_late(void) { return atomic_load(&lane->late) == atomic_load(&lane->event); }

static void leave(void) {
    char here;
    if ((uintptr_t)&here < lane->stack_low + HOST_STACK) stop(STACK_FULL);
    lane->inside = 0;
    atomic_signal_fence(memory_order_seq_cst);
}

static void enter(void) {
    lane->inside = 1;
    atomic_signal_fence(memory_order_seq_cst);
    if (is_late()) stop(INTERRUPTED);
}

static void on_interrupt(int sig) {
    (void)sig;
    if (lane && lane->inside && is_late()) stop(INTERRUPTED);
}

static void on_fault(int sig, siginfo_t *info, void *context) {
    if (lane && lane->inside) {
        uintptr_t at = (uintptr_t)info->si_addr, memory = (uintptr_t)lane->current->memory;
        if (memory && at >= memory && at < memory + RESERVED) stop(OUT_OF_BOUNDS);
        if (at + (1 << 20) >= lane->stack_low && at < lane->stack_low + 65536) stop(STACK_FULL);
    }
    /* Not the module's doing, or not a fault that the sandbox foresees: end the process. */
    (void)context;
    sigaction(sig, sig == SIGSEGV ? &old_segv : &old_bus, NULL);
}

/* Interrupts events that have had their time. */
static void *watch(void *unused) {
    (void)unused;
    for (;;) {
        usleep(20000);
        int64_t now = clock_ms(CLOCK_MONOTONIC);
        pthread_mutex_lock(&lanes_lock);
        for (struct cytra_lane *l = lanes; l; l = l->link) {
            int64_t event = atomic_load(&l->event), until = atomic_load(&l->until);
            if (until && now > until) {
                atomic_store(&l->late, event);
                pthread_kill(l->thread, SIGUSR2);
            }
        }
        pthread_mutex_unlock(&lanes_lock);
    }
    return NULL;
}

/* ---- What the module may call ---- */

static void host_trap(int why) { stop(why); }

static uint8_t *host_reserve(uint64_t size) {
    leave();
    if (lane->current->memory || size > MAX_MEMORY) stop(NO_MEMORY);
    uint8_t *p = mmap(NULL, RESERVED, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) stop(NO_MEMORY);
    lane->current->memory = p;
    if (size && mprotect(p, size, PROT_READ | PROT_WRITE)) stop(NO_MEMORY);
    lane->current->size = size;
    enter();
    return p;
}

static int host_grow(uint64_t from, uint64_t to) {
    if (to < from || to > MAX_MEMORY) return 0;
    leave();
    int ok = to == from || !mprotect(lane->current->memory + from, to - from, PROT_READ | PROT_WRITE);
    if (ok) lane->current->size = to;
    enter();
    return ok;
}

static void *host_table(void *old, uint64_t size) {
    if (size > MAX_MEMORY / 8) return NULL;
    leave();
    struct cytra_instance *i = lane->current;
    void *p = realloc(old, size ? size : 1);
    if (old || i->table_count == MAX_TABLES) i->table_grown = 1;
    else if (p) {
        i->tables[i->table_count].data = p;
        i->tables[i->table_count++].size = size;
    }
    enter();
    return p;
}

static int reserve(struct buffer *b, size_t more) {
    if (b->cap - b->len >= more) return 1;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap - b->len < more) cap *= 2;
    uint8_t *p = realloc(b->data, cap);
    if (!p) return 0;
    b->data = p;
    b->cap = cap;
    return 1;
}

static int put_frame(struct buffer *b, uint8_t code, const uint8_t *body, uint32_t len) {
    if (!reserve(b, (size_t)len + 5)) return 0;
    uint32_t n = len + 1;
    uint8_t head[5] = {n, n >> 8, n >> 16, n >> 24, code};
    memcpy(b->data + b->len, head, 5);
    memcpy(b->data + b->len + 5, body, len);
    b->len += (size_t)len + 5;
    return 1;
}

static int flush(struct buffer *b) {
    size_t done = 0;
    while (done < b->len) {
        ssize_t n = send(lane->fd, b->data + done, b->len - done, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        done += (size_t)n;
    }
    b->len = 0;
    return 1;
}

/* The answer to a host call: one frame, and nothing after it, for the node waits meanwhile. */
static int receive(void) {
    struct buffer *b = &lane->rx;
    b->len = 0;
    size_t want = 5;
    while (b->len < want) {
        if (!reserve(b, want - b->len < 65536 ? 65536 : want - b->len)) return 0;
        ssize_t n = recv(lane->fd, b->data + b->len, b->cap - b->len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        b->len += (size_t)n;
        if (b->len >= 5) want = 4 + (size_t)(b->data[0] | b->data[1] << 8 | b->data[2] << 16 | (uint32_t)b->data[3] << 24);
        if (want < 5) return 0;
    }
    return b->len == want;
}

/* `at` and `len` were checked against the module's memory by the glue. */
static uint64_t host_call(uint32_t code, const uint8_t *args, uint32_t len) {
    leave();
    lane->current->spoke = 1;
    /* The codes that end an event are not the module's to send. */
    if (code > 255 || !allowed[code]) stop(BAD_CALL);
    if (!put_frame(&lane->tx, code, args, len)) stop(NO_MEMORY);
    lane->next_len = 0;
    if (oneway[code] && lane->tx.len < FLUSH_AT) { enter(); return 0; }
    if (!flush(&lane->tx)) stop(LANE_BROKE);
    if (oneway[code]) { enter(); return 0; }
    if (!receive()) stop(LANE_BROKE);
    lane->next = lane->rx.data + 5;
    lane->next_len = lane->rx.len - 5;
    uint64_t out = lane->next_len | (lane->rx.data[4] == reply_ok ? 0 : 1ull << 63);
    enter();
    return out;
}

static void host_take(uint8_t *to, uint32_t len) {
    size_t n = len < lane->next_len ? len : lane->next_len;
    if (n) memcpy(to, lane->next, n);
    lane->next_len = 0;
}

static void host_answer(uint32_t ok, const uint8_t *body, uint32_t len) {
    leave();
    lane->answer.len = 0;
    lane->answered = ok ? 1 : 2;
    if (!put_frame(&lane->answer, ok ? done_ok : done_err, body, len)) stop(NO_MEMORY);
    enter();
}

static int64_t host_now_ms(void) {
    lane->current->spoke = 1;
    return clock_ms(CLOCK_REALTIME);
}

static const struct cytra_host host = {
    CYTRA_ABI, host_trap, host_reserve, host_grow, host_table, host_call, host_take, host_answer, host_now_ms,
};

/* ---- What sandbox.blood calls ---- */

/* `codes` are DONE_OK, DONE_ERR and REPLY_OK, and then pairs: a call's code, and whether it is one-way. */
int32_t cytra_sandbox_load(const char *path, const uint8_t *codes, size_t len, int64_t limit_ms) {
    void *so = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!so) { fprintf(stderr, "sandbox: %s\n", dlerror()); return 0; }
    module = dlsym(so, "cytra_module");
    if (!module || module->abi != CYTRA_ABI) { fprintf(stderr, "sandbox: the module is for another version of cytra\n"); return 0; }
    module->bind(&host);
    for (size_t i = 3; i + 1 < len; i += 2) { allowed[codes[i]] = 1; oneway[codes[i]] = codes[i + 1]; }
    done_ok = codes[0];
    done_err = codes[1];
    reply_ok = codes[2];
    time_limit = limit_ms;

    struct sigaction sa = {0};
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sa.sa_sigaction = on_fault;
    if (sigaction(SIGSEGV, &sa, &old_segv) || sigaction(SIGBUS, &sa, &old_bus)) return 0;
    sa.sa_flags = SA_ONSTACK | SA_NODEFER | SA_RESTART;
    sa.sa_handler = on_interrupt;
    if (sigaction(SIGUSR2, &sa, NULL)) return 0;
#ifdef __linux__
    /* Now, because the process gives up opening files (jail.c). */
    pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
#endif
    pthread_t t;
    return !pthread_create(&t, NULL, watch, NULL) && !pthread_detach(t);
}

void cytra_sandbox_free(uint64_t handle) {
    struct cytra_instance *i = (struct cytra_instance *)handle;
    module->clear(i->module);
    if (i->memory) munmap(i->memory, RESERVED);
    free(i->fresh);
    free(i->module);
    free(i);
}

/* Makes the calling thread one that runs events, on the node's connection `fd`. */
int32_t cytra_sandbox_lane_open(int32_t fd) {
    struct cytra_lane *l = calloc(1, sizeof *l);
    if (!l) return 0;
    l->fd = fd;
    l->thread = pthread_self();
#ifdef __APPLE__
    l->stack_low = (uintptr_t)pthread_get_stackaddr_np(l->thread) - pthread_get_stacksize_np(l->thread);
#else
    pthread_attr_t a;
    void *low;
    size_t size;
    if (pthread_getattr_np(l->thread, &a)) { free(l); return 0; }
    pthread_attr_getstack(&a, &low, &size);
    pthread_attr_destroy(&a);
    l->stack_low = (uintptr_t)low;
#endif
    l->alt = malloc(ALT_STACK);
    stack_t s = {.ss_sp = l->alt, .ss_size = ALT_STACK};
    if (!l->alt || sigaltstack(&s, &l->old_alt)) { free(l->alt); free(l); return 0; }
    lane = l;
    pthread_mutex_lock(&lanes_lock);
    l->link = lanes;
    lanes = l;
    pthread_mutex_unlock(&lanes_lock);
    return 1;
}

void cytra_sandbox_lane_close(void) {
    struct cytra_lane *l = lane;
    if (l->spare) cytra_sandbox_free((uint64_t)l->spare);
    pthread_mutex_lock(&lanes_lock);
    for (struct cytra_lane **p = &lanes; *p; p = &(*p)->link) if (*p == l) { *p = l->link; break; }
    pthread_mutex_unlock(&lanes_lock);
    lane = NULL;
    sigaltstack(&l->old_alt, NULL);
    free(l->alt);
    free(l->tx.data);
    free(l->rx.data);
    free(l->answer.data);
    free(l);
}

/* Starts the clock and runs `what` as module code. Returns why it stopped, or 0. */
static int run(struct cytra_instance *i, int opening, uint32_t code, uint32_t len) {
    lane->current = i;
    atomic_store(&lane->until, 0);
    atomic_fetch_add(&lane->event, 1);
    lane->tx.len = 0;
    lane->answered = 0;
    atomic_store(&lane->until, clock_ms(CLOCK_MONOTONIC) + time_limit);
    int why = sigsetjmp(lane->stop, 0);
    if (!why) {
        enter();
        if (opening) i->app = module->open(i->module);
        else module->event(i->module, i->app, code, len);
        leave();
    }
    atomic_store(&lane->until, 0);
    lane->current = NULL;
    lane->next_len = 0;
    return why;
}

/* A new instance, or 0 with the reason in `why`. */
uint64_t cytra_sandbox_open(int32_t *why) {
    struct cytra_instance *i = calloc(1, sizeof *i);
    *why = NO_MEMORY;
    if (!i) return 0;
    i->module = calloc(1, module->size);
    if (!i->module) { free(i); return 0; }
    *why = run(i, 1, 0, 0);
    if (!*why) return (uint64_t)i;
    cytra_sandbox_free((uint64_t)i);
    return 0;
}

/* ---- New instances for events without an actor ----
 *
 * Each of these events gets an instance as new, and mapping one costs more than most events. So a
 * lane renews the instance it has: its memory is a private mapping of an image of a new instance's,
 * and the pages that were written get the image's content back. That works because a module that has not used the host is
 * deterministic: every new instance is the same but for the addresses in `module`. */

static pthread_mutex_t image_lock = PTHREAD_MUTEX_INITIALIZER;
static int image = -1;
static const uint8_t *image_bytes;
static uint64_t image_size;

static size_t save(struct cytra_instance *i, uint8_t *to, int back) {
    size_t at = 0;
    for (int t = -1; t < i->table_count; t++) {
        void *p = t < 0 ? i->module : i->tables[t].data;
        size_t n = t < 0 ? module->size : i->tables[t].size;
        if (to) memcpy(back ? p : to + at, back ? to + at : p, n);
        at += n;
    }
    return at;
}

/* Puts the image under a new instance's memory, and remembers the rest. */
static void make_renewable(struct cytra_instance *i) {
#ifdef __linux__
    if (i->spoke || i->table_grown || !i->memory || !i->size) return;
    pthread_mutex_lock(&image_lock);
    if (image < 0) {
        int fd = memfd_create("cytra-image", MFD_CLOEXEC);
        uint64_t done = 0;
        while (fd >= 0 && done < i->size) {
            ssize_t n = write(fd, i->memory + done, i->size - done);
            if (n <= 0) { close(fd); fd = -1; } else done += (uint64_t)n;
        }
        void *p = fd < 0 ? MAP_FAILED : mmap(NULL, i->size, PROT_READ, MAP_SHARED, fd, 0);
        if (p != MAP_FAILED) {
            image = fd;
            image_bytes = p;
            image_size = i->size;
        }
    }
    pthread_mutex_unlock(&image_lock);
    if (image < 0 || image_size != i->size) return;
    uint8_t *fresh = malloc(save(i, NULL, 0));
    if (!fresh) return;
    save(i, fresh, 0);
    /* If this fails the memory may be gone: `renew` is not reached, and a run would fault. */
    if (mmap(i->memory, i->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, image, 0) == MAP_FAILED) { free(fresh); return; }
    i->fresh = fresh;
#else
    (void)i;
#endif
}

/* Copies the image over the written pages. Returns 0 if that is not possible or not worth it.
 * Dropping them instead costs a fault for each one in the next event. */
static int clean(struct cytra_instance *i) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE), count = image_size / page, few = 64;
    uint64_t flags[4096];
    if (pagemap < 0 || i->size != image_size || count > 4096) return 0;
    if (pread(pagemap, flags, count * 8, (off_t)((uintptr_t)i->memory / page * 8)) != (ssize_t)(count * 8)) return 0;
    for (size_t n = 0; n < count; n++) {
        /* Bit 63: in memory. 62: swapped out. 61: still the image's own page. */
        if (!(flags[n] >> 62) || flags[n] >> 61 & 1) continue;
        if (!few--) return 0;
        memcpy(i->memory + n * page, image_bytes + n * page, page);
    }
    return 1;
}

static int renew(struct cytra_instance *i) {
    if (!i->fresh || i->table_grown) return 0;
    if (!clean(i)) {
        if (madvise(i->memory, i->size, MADV_DONTNEED)) return 0;
        if (i->size > image_size && mprotect(i->memory + image_size, i->size - image_size, PROT_NONE)) return 0;
        i->size = image_size;
    }
    save(i, i->fresh, 1);
    return 1;
}

/* An instance as new, for one event; give it back to `cytra_sandbox_return` if it ended well. */
uint64_t cytra_sandbox_borrow(int32_t *why) {
    struct cytra_instance *i = lane->spare;
    lane->spare = NULL;
    if (i) return (uint64_t)i;
    i = (struct cytra_instance *)cytra_sandbox_open(why);
    if (i) make_renewable(i);
    return (uint64_t)i;
}

void cytra_sandbox_return(uint64_t handle) {
    struct cytra_instance *i = (struct cytra_instance *)handle;
    if (!lane->spare && renew(i)) lane->spare = i;
    else cytra_sandbox_free(handle);
}

static int run_event(struct cytra_instance *i, uint32_t code, const uint8_t *body, size_t len) {
    if (len > MAX_MEMORY) return NO_MEMORY;
    lane->next = body;
    lane->next_len = len;
    int why = run(i, 0, code, (uint32_t)len);
    if (why) return why;
    if (!lane->answered) return NO_ANSWER;
    if (!flush(&lane->tx) || !flush(&lane->answer)) return LANE_BROKE;
    return lane->answered == 1 ? ANSWERED : REFUSED;
}

static void trim(struct buffer *b) {
    if (b->cap <= KEEP) return;
    free(b->data);
    *b = (struct buffer){0};
}

/* Runs an event and sends the instance's answer. Any result but ANSWERED ends the instance; after
 * REFUSED the answer, an error, has been sent too, and after the others nothing was. */
int32_t cytra_sandbox_run(uint64_t handle, uint32_t code, const uint8_t *body, size_t len) {
    int why = run_event((struct cytra_instance *)handle, code, body, len);
    trim(&lane->tx);
    trim(&lane->rx);
    trim(&lane->answer);
    return why;
}

/* The path of this program, to start it again as a sandbox. Returns its length, or 0. */
size_t cytra_sandbox_self(uint8_t *out, size_t cap) {
#ifdef __APPLE__
    uint32_t n = (uint32_t)cap;
    return _NSGetExecutablePath((char *)out, &n) ? 0 : strlen((char *)out);
#else
    /* The link itself: it goes on naming this program when its file is replaced. */
    static const char self[] = "/proc/self/exe";
    if (cap < sizeof self) return 0;
    memcpy(out, self, sizeof self);
    return sizeof self - 1;
#endif
}

/* The text of abi.h and glue.c, which `cytra deploy` compiles with each application. */
#ifdef __APPLE__
#define NAME(x) "_" #x
#else
#define NAME(x) #x
#endif
#define TEXT(name, file) \
    __asm__(".data\n" NAME(name) ":\n.incbin \"" file "\"\n" NAME(name##_end) ":\n.byte 0\n.text\n"); \
    extern const uint8_t name[], name##_end[]
TEXT(cytra_text_abi, "abi.h");
TEXT(cytra_text_glue, "glue.c");

/* Copies text 0 or 1 into `out` if it fits, and returns its length. */
size_t cytra_sandbox_text(uint32_t which, uint8_t *out, size_t cap) {
    const uint8_t *from = which ? cytra_text_glue : cytra_text_abi;
    size_t len = (size_t)((which ? cytra_text_glue_end : cytra_text_abi_end) - from);
    if (len <= cap) memcpy(out, from, len);
    return len;
}
