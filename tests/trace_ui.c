/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* RAM diagnostic only. Loaded by the original launcher without changing
 * its return values or injecting input. Never installed in the rootfs. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define TRACE(...) do { int saved = errno; dprintf(2, __VA_ARGS__); errno = saved; } while (0)

int open64(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    int fd = openat64(AT_FDCWD, path, flags, mode);
    TRACE("open %s fd=%d errno=%d\n", path, fd, fd < 0 ? errno : 0);
    return fd;
}

int ioctl(int fd, unsigned long op, ...) {
    int (*next)(int, unsigned long, ...) = dlsym(RTLD_NEXT, "ioctl");
    va_list args;
    va_start(args, op);
    void *p = va_arg(args, void *);
    va_end(args);
    int rc = next(fd, op, p);
    TRACE("ioctl fd=%d op=%lx result=%d errno=%d\n", fd, op, rc, rc < 0 ? errno : 0);
    if (rc < 0) return rc;
    if (op == FBIOGET_FSCREENINFO) {
        struct fb_fix_screeninfo *f = p;
        TRACE("stride=%u size=%u\n", f->line_length, f->smem_len);
    } else if (op == FBIOGET_VSCREENINFO) {
        struct fb_var_screeninfo *v = p;
        TRACE("%ux%u virtual=%ux%u offset=%u,%u bpp=%u R=%u:%u G=%u:%u B=%u:%u A=%u:%u\n",
              v->xres, v->yres, v->xres_virtual, v->yres_virtual, v->xoffset, v->yoffset,
              v->bits_per_pixel, v->red.offset, v->red.length, v->green.offset, v->green.length,
              v->blue.offset, v->blue.length, v->transp.offset, v->transp.length);
    } else if (op == EVIOCGNAME(63)) TRACE("input=%.63s\n", (char *)p);
    return rc;
}

void *mmap64(void *addr, size_t length, int prot, int flags, int fd, off64_t offset) {
    void *(*next)(void *, size_t, int, int, int, off64_t) = dlsym(RTLD_NEXT, "mmap64");
    void *result = next(addr, length, prot, flags, fd, offset);
    TRACE("map fd=%d size=%zu errno=%d\n", fd, length, result == MAP_FAILED ? errno : 0);
    return result;
}
