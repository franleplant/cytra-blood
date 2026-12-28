/* The second barrier: what a module could still do if it got out of the first, the translation by
 * wasm2c. The process that runs modules gives up nearly every system call before it runs any. It can
 * compute, use the memory it has, start threads, and talk over the connections it holds. It cannot
 * open a file or a socket, start a program, look into another process, or make new code runnable.
 *
 * It still has to get connections to the node. Another process, its parent, makes those and passes
 * them on. The parent runs no module code. Linux only; elsewhere there is no filter. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* The jailed process's end of the pair on which its parent passes connections. */
static int parent = -1;

static int dial(const char *path) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof a.sun_path) return -1;
    strcpy(a.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    while (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof a)) {
        if (errno == EINTR) continue;
        close(fd);
        fd = -1;
    }
    return fd;
}

union control { struct cmsghdr head; char space[CMSG_SPACE(sizeof(int))]; };

static int pass(int to, int fd) {
    char byte = 0;
    struct iovec part = {&byte, 1};
    union control c = {0};
    struct msghdr m = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = c.space, .msg_controllen = sizeof c.space};
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = CMSG_LEN(sizeof fd);
    memcpy(CMSG_DATA(h), &fd, sizeof fd);
    ssize_t n;
    while ((n = sendmsg(to, &m, MSG_NOSIGNAL)) < 0 && errno == EINTR) {}
    return n == 1;
}

/* The parent's work: for each control byte from the node, one more connection for the child. It ends
 * with either of them, and its end is the child's. */
static _Noreturn void broker(const char *path, int child) {
    char byte;
    /* The child says when it is ready; the node hears of it by the first connection. */
    if (read(child, &byte, 1) != 1) _exit(1);
    int node = dial(path);
    if (node < 0) _exit(1);
    struct pollfd on[2] = {{.fd = node, .events = POLLIN}, {.fd = child, .events = POLLIN}};
    for (;;) {
        if (poll(on, 2, -1) < 0 && errno != EINTR) _exit(1);
        if (on[1].revents) _exit(1);
        if (!on[0].revents) continue;
        if (read(node, &byte, 1) != 1) _exit(0);
        int fd = dial(path);
        if (fd < 0 || !pass(child, fd)) _exit(1);
        close(fd);
    }
}

#ifdef __linux__
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/syscall.h>

#if defined(__x86_64__)
#define ARCH AUDIT_ARCH_X86_64
#elif defined(__aarch64__)
#define ARCH AUDIT_ARCH_AARCH64
#else
#error "the system call filter knows x86-64 and arm64"
#endif

/* The low halves of a call's arguments. Both machines are little-endian. */
#define LOAD(what) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, what))
#define RETURN(what) BPF_STMT(BPF_RET | BPF_K, what)
#define REFUSE(code) RETURN(SECCOMP_RET_ERRNO | (code))
#define ALLOW(name) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_##name, 0, 1), RETURN(SECCOMP_RET_ALLOW)
/* Allowed if none of `bits` is set in an argument. */
#define WITHOUT(name, arg, bits) \
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_##name, 0, 4), LOAD(args[arg]), \
    BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, bits, 0, 1), REFUSE(EPERM), RETURN(SECCOMP_RET_ALLOW)
/* Allowed if one of `bits` is. */
#define WITH(name, arg, bits) \
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_##name, 0, 4), LOAD(args[arg]), \
    BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, bits, 1, 0), REFUSE(EPERM), RETURN(SECCOMP_RET_ALLOW)
/* Allowed if an argument is `value`. */
#define ONLY(name, arg, value) \
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_##name, 0, 4), LOAD(args[arg]), \
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, value, 1, 0), REFUSE(EPERM), RETURN(SECCOMP_RET_ALLOW)

static int filter(void) {
    struct sock_filter program[] = {
        LOAD(arch),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ARCH, 1, 0), RETURN(SECCOMP_RET_KILL_PROCESS),
        LOAD(nr),
        /* The connections and files it holds. `recvmsg` is how it gets another connection. */
        ALLOW(recvfrom), ALLOW(sendto), ALLOW(recvmsg), ALLOW(read), ALLOW(write), ALLOW(pread64), ALLOW(close),
        ALLOW(ppoll),
        /* Memory, but none that can be run. */
        WITHOUT(mmap, 2, PROT_EXEC), WITHOUT(mprotect, 2, PROT_EXEC),
        ALLOW(munmap), ALLOW(mremap), ALLOW(madvise), ALLOW(brk), ALLOW(memfd_create),
        /* Threads. What `clone3` is to do cannot be seen here, and the C library goes on to `clone`. */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_clone3, 0, 1), REFUSE(ENOSYS),
        WITH(clone, 0, CLONE_THREAD),
        ALLOW(futex), ALLOW(set_robust_list), ALLOW(rseq), ALLOW(sched_getaffinity), ALLOW(sched_yield),
        ALLOW(getpid), ALLOW(gettid), ALLOW(exit), ALLOW(exit_group),
        /* Signals, to itself only. */
        ONLY(tgkill, 0, (uint32_t)getpid()),
        ALLOW(rt_sigaction), ALLOW(rt_sigprocmask), ALLOW(rt_sigreturn), ALLOW(sigaltstack), ALLOW(restart_syscall),
        ALLOW(clock_gettime), ALLOW(clock_nanosleep), ALLOW(nanosleep), ALLOW(getrandom),
        REFUSE(EPERM),
    };
    struct sock_fprog all = {sizeof program / sizeof *program, program};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) return 0;
    /* For the threads that run already, too. */
    return syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &all) == 0;
}
#endif

/* Splits the process. Returns 1 in the one to be jailed, and not at all in its parent, which goes on
 * to connect to the node at `path`. Call it before there are threads. */
int32_t cytra_sandbox_split(const char *path) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return 0;
    pid_t self = getpid(), child = fork();
    if (child < 0) return 0;
    if (child > 0) {
        close(pair[1]);
        broker(path, pair[0]);
    }
    close(pair[0]);
    parent = pair[1];
#ifdef __linux__
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != self) _exit(1);
#else
    (void)self;
#endif
    return 1;
}

/* Gives up what modules must not have, and tells the parent to begin. Returns 0 if it cannot. */
int32_t cytra_sandbox_jail(void) {
#ifdef __linux__
    if (!filter()) {
        fprintf(stderr, "sandbox: no system call filter: %s\n", strerror(errno));
        return 0;
    }
#endif
    return send(parent, "+", 1, 0) == 1;
}

/* The next connection to the node, or -1 when there will be no more. */
int32_t cytra_sandbox_connection(void) {
    char byte;
    struct iovec part = {&byte, 1};
    union control c;
    struct msghdr m = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = c.space, .msg_controllen = sizeof c.space};
    ssize_t n;
    while ((n = recvmsg(parent, &m, 0)) < 0 && errno == EINTR) {}
    struct cmsghdr *h = n == 1 ? CMSG_FIRSTHDR(&m) : NULL;
    if (!h || h->cmsg_type != SCM_RIGHTS || h->cmsg_len != CMSG_LEN(sizeof(int))) return -1;
    int fd;
    memcpy(&fd, CMSG_DATA(h), sizeof fd);
    return fd;
}
