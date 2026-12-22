/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Exercise the PID 1 handoff without mounting or changing the host root. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <glob.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static enum failure { NONE, NO_DEVTMPFS, MOUNT, COPY, PIVOT, EXEC, MOVE, BUSY } fail;
static int tmpfs, pivoted, reexecuted, moved, released, marked;
static jmp_buf exec_target;

static int test_glob(const char *pattern, int flags, void *error, glob_t *files) {
    assert(!strcmp(pattern, "/*") && (flags & GLOB_DOOFFS) && !error && files->gl_offs == 3);
    static char *names[] = {NULL, NULL, NULL, "/.", "/bin", "/dev", "/..", "/tmp", "/usr", NULL};
    files->gl_pathv = names;
    files->gl_pathc = 6;
    return 0;
}

static int test_execv(const char *path, char **args) {
    assert(!strcmp(path, "/bin/cp") && !strcmp(args[0], "cp") && !strcmp(args[1], "-a"));
    assert(!strcmp(args[2], "/bin") && !strcmp(args[3], "/usr") && !strcmp(args[4], "/tmp/") && !args[5]);
    longjmp(exec_target, 1);
}

static int test_mount(const char *source, const char *target, const char *type,
                      unsigned long flags, const char *options) {
    if (flags == MS_MOVE) {
        assert(reexecuted && !strcmp(source, "/.oldroot/dev") && !strcmp(target, "/dev"));
        if (fail == NO_DEVTMPFS) { errno = EINVAL; return -1; }
        if (fail == MOVE) { errno = EPERM; return -1; }
        moved = 1;
    } else {
        assert(!strcmp(target, "/tmp") && !strcmp(type, "tmpfs") && strstr(options, "size="));
        if (fail == MOUNT) return -1;
        tmpfs = 1;
    }
    return 0;
}

static int test_mkdir(const char *path, mode_t mode) {
    assert(tmpfs && !pivoted && !strncmp(path, "/tmp/", 5) && mode);
    return 0;
}

static pid_t test_waitpid(pid_t pid, int *status, int flags) {
    assert(tmpfs && !pivoted && pid == 7 && !flags);
    *status = fail == COPY ? 1 << 8 : 0;
    return pid;
}

static long test_syscall(long nr, const char *root, const char *old) {
    assert(nr == SYS_pivot_root && tmpfs && fail != COPY);
    assert(!strcmp(root, "/tmp") && !strcmp(old, "/tmp/.oldroot"));
    if (fail == PIVOT) return -1;
    pivoted = 1;
    return 0;
}

static int test_umount(const char *path) {
    if (pivoted) {
        assert(reexecuted && (moved || fail == NO_DEVTMPFS) && !strcmp(path, "/.oldroot"));
        if (fail == BUSY) return -1;
        released = 1;
    } else {
        assert(tmpfs && !strcmp(path, "/tmp"));
        tmpfs = 0;
    }
    return 0;
}

static int test_rename(const char *old, const char *marker) {
    assert(released && !strcmp(old, "/.oldroot") && !strcmp(marker, "/.sdcr-ram"));
    marked = 1;
    return 0;
}

static int test_execl(const char *path, const char *name, const char *arg, char *end) {
    assert(!end);
    if (!strcmp(path, "/linuxrc")) {
        assert(pivoted && !reexecuted && !strcmp(arg, "--release"));
        if (fail == EXEC) return -1;
        reexecuted = 1;
        longjmp(exec_target, 1);
    }
    assert(!strcmp(path, "/bin/busybox") && !strcmp(name, "busybox") && !strcmp(arg, "init"));
    longjmp(exec_target, 2);
}

#define getpid() 1
#define fork() 7
#define waitpid test_waitpid
#define glob test_glob
#define execv test_execv
#define execl test_execl
#define mount test_mount
#define mkdir test_mkdir
#define syscall test_syscall
#define umount test_umount
#define rename test_rename
#define perror(msg) assert(fail != NONE && (msg)[0])
#define main linuxrc
#include "../recovery/linuxrc.c"
#undef main

static void run(enum failure which) {
    fail = which;
    tmpfs = pivoted = reexecuted = moved = released = marked = 0;
    char *args[] = {"linuxrc", "--release", NULL};
    switch (setjmp(exec_target)) {
    case 0: linuxrc(1, args); assert(0);
    case 1: linuxrc(2, args); assert(0);
    case 2: break; /* BusyBox init reached. */
    }
    assert(marked == (which == NONE || which == NO_DEVTMPFS));
    if (which == MOUNT || which == COPY || which == PIVOT) assert(!tmpfs && !pivoted);
    else assert(pivoted && tmpfs);
}

int main(void) {
    if (!setjmp(exec_target)) copy_root();
    for (enum failure which = NONE; which <= BUSY; ++which) run(which);
    puts("Recovery RAM handoff and stock-root fallback checks passed");
    return 0;
}
