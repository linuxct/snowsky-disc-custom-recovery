/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* PID 1, before BusyBox init mounts anything. No /proc or /sys yet. */
#define _GNU_SOURCE
#include <errno.h>
#include <glob.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

/* Use the stock BusyBox archive copy, including symlinks, modes and owners.
 * Neither the kernel's devtmpfs nor the destination may enter the walk. */
static void copy_root(void) {
    glob_t files = {.gl_offs = 3}; /* cp, -a and the destination */
    if (glob("/*", GLOB_DOOFFS | GLOB_PERIOD | GLOB_NOSORT | GLOB_ERR, NULL, &files)) _exit(1);
    char **args = files.gl_pathv;
    args[0] = "cp";
    args[1] = "-a";
    size_t n = 2;
    for (size_t i = 0; i < files.gl_pathc; ++i) {
        char *p = args[files.gl_offs + i];
        if (strcmp(p, "/.") && strcmp(p, "/..") && strcmp(p, "/dev") && strcmp(p, "/tmp"))
            args[n++] = p;
    }
    args[n++] = "/tmp/";
    args[n] = NULL;
    execv("/bin/cp", args);
    _exit(1);
}

static int prepare(void) {
    if (mkdir("/tmp/dev", 0755) || mkdir("/tmp/tmp", 01777) || mkdir("/tmp/.oldroot", 0700)) return -1;
    pid_t pid = fork();
    if (!pid) copy_root();
    if (pid < 0) return -1;
    int status;
    pid_t done;
    do done = waitpid(pid, &status, 0); while (done < 0 && errno == EINTR);
    if (done != pid) return -1;
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        errno = EIO;
        return -1;
    }
    return syscall(SYS_pivot_root, "/tmp", "/tmp/.oldroot");
}

int main(int argc, char **argv) {
    if (getpid() != 1) return 1;
    if (argc == 2 && !strcmp(argv[1], "--release")) {
        /* The first exec released the old executable and its shared objects.
         * Move the console mount too. Never lazily detach the NAND root. */
        /* Some kernels leave /dev as a plain directory until inittab.
         * MS_MOVE then returns EINVAL. A real mount left behind still
         * prevents the ordinary (non-lazy) unmount below. */
        if ((mount("/.oldroot/dev", "/dev", NULL, MS_MOVE, NULL) && errno != EINVAL) ||
            umount("/.oldroot") || rename("/.oldroot", "/.sdcr-ram"))
            perror("SDCR: Recovery still busy");
    } else if (mount("sdcr", "/tmp", "tmpfs", 0, "size=48m,mode=0755")) {
        perror("SDCR: cannot mount RAM root");
    } else if (prepare()) {
        perror("SDCR: cannot prepare RAM root");
        umount("/tmp");
    } else {
        execl("/linuxrc", "linuxrc", "--release", (char *)NULL);
        perror("SDCR: cannot release old root");
    }
    /* On any failure init can still start; no marker means no self-flash. */
    execl("/bin/busybox", "busybox", "init", (char *)NULL);
    perror("SDCR: cannot start init");
    return 1;
}
