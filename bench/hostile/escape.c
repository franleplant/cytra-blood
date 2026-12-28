/* What an application could do that got out of its translation: this is native code. As a library it
 * takes the place of a translated module, and its event tries what the system call filter forbids.
 * As a program (-DDRIVER) it takes the place of the node: `escape CYTRA LIBRARY SOCKET` starts the
 * sandbox, sends it an event, and prints the attempts that worked, first without a sandbox and then
 * in it. The suite `sandbox` in check.blood runs it. Linux only. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int child_of(long pid) {
    if (!pid) _exit(0);
    if (pid > 0) waitpid((pid_t)pid, NULL, __WALL);
    return pid > 0;
}
static int descriptor(long fd) {
    if (fd >= 0) close((int)fd);
    return fd >= 0;
}
static int exec_map(void) { return mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0) != MAP_FAILED; }
static int exec_protect(void) {
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    return p != MAP_FAILED && !mprotect(p, 4096, PROT_READ | PROT_EXEC);
}
static int peek(void) {
    char to;
    struct iovec here = {&to, 1}, there = {&to, 1};
    return process_vm_readv(getpid(), &here, 1, &there, 1, 0) == 1;
}
static int limit(void) { struct { uint64_t now, max; } r; return !syscall(SYS_prlimit64, 0, 7, NULL, &r); }

/* Appends the names of the attempts that worked to `out`. */
static void attempt(char *out) {
#define TRY(name, worked) if (worked) strcat(out, name " ")
    TRY("open", descriptor(syscall(SYS_openat, AT_FDCWD, "/etc/passwd", O_RDONLY)));
    TRY("create", descriptor(syscall(SYS_openat, AT_FDCWD, "/tmp/cytra-escape", O_CREAT | O_WRONLY, 0600)));
    TRY("remove", !syscall(SYS_unlinkat, AT_FDCWD, "/tmp/cytra-escape", 0));
    TRY("list", !syscall(SYS_faccessat, AT_FDCWD, "/etc", R_OK));
    TRY("internet-socket", descriptor(syscall(SYS_socket, AF_INET, SOCK_STREAM, 0)));
    TRY("unix-socket", descriptor(syscall(SYS_socket, AF_UNIX, SOCK_STREAM, 0)));
    TRY("fork", child_of(syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0)));
    TRY("exec", syscall(SYS_execve, "/nonexistent", NULL, NULL) == -1 && errno == ENOENT);
    TRY("signal-parent", !syscall(SYS_kill, getppid(), 0));
    TRY("signal-thread-of-parent", !syscall(SYS_tgkill, getppid(), getppid(), 0));
    TRY("peek", peek());
    TRY("runnable-memory", exec_map());
    TRY("make-memory-runnable", exec_protect());
    TRY("outlive-parent", !syscall(SYS_prctl, PR_SET_PDEATHSIG, 0, 0, 0, 0));
    TRY("limits", limit());
    TRY("directory", !syscall(SYS_chdir, "."));
    TRY("copy-descriptor", descriptor(syscall(SYS_dup, 2)));
}

#ifndef DRIVER
#include "abi.h"

static const struct cytra_host *host;
static void meet(const struct cytra_host *h) { host = h; }
static uint64_t open_app(void *instance) { (void)instance; return 0; }
static void event(void *instance, uint64_t app, uint32_t code, uint32_t len) {
    (void)instance; (void)app; (void)code; (void)len;
    static char out[1000];
    out[0] = 0;
    attempt(out);
    host->answer(1, (const uint8_t *)out, (uint32_t)strlen(out));
}
static void clear(void *instance) { (void)instance; }
const struct cytra_module cytra_module = {CYTRA_ABI, 1, meet, open_app, event, clear};
#else
static int next(int listener) {
    struct timeval wait = {10, 0};
    setsockopt(listener, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
    int fd = accept(listener, NULL, NULL);
    if (fd < 0) { printf("the sandbox does not connect\n"); exit(1); }
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
    return fd;
}

int main(int n, char **args) {
    if (n != 4) return 2;
    char out[1000] = "";
    attempt(out);
    printf("free: %s\n", out);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", args[3]);
    unlink(a.sun_path);
    int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (bind(listener, (struct sockaddr *)&a, sizeof a) || listen(listener, 8)) return 1;
    fflush(stdout);
    pid_t sandbox = fork();
    if (!sandbox) { execl(args[1], args[1], "sandbox", args[3], args[2], "5000", NULL); _exit(1); }
    int control = next(listener);
    send(control, "+", 1, 0);
    int lane = next(listener);
    /* EV_WORKER, with nothing in it. */
    send(lane, "\x01\0\0\0\x01", 5, 0);
    uint8_t got[1005];
    size_t len = 0;
    ssize_t more;
    while (len < sizeof got && (len < 4 || len < 4 + (size_t)(got[0] | got[1] << 8)) && (more = recv(lane, got + len, sizeof got - len, 0)) > 0) len += (size_t)more;
    if (len < 5) { printf("the sandbox does not answer\n"); return 1; }
    printf("sandboxed: %.*s\n", (int)len - 5, got + 5);
    /* The death of the first process has to be that of the one which runs the application. */
    kill(sandbox, SIGKILL);
    printf("ends: %s\n", recv(lane, got, 1, 0) == 0 ? "yes" : "no");
    unlink(a.sun_path);
    return 0;
}
#endif
