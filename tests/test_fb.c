/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* QEMU linux-user forwards syscalls to the host. Replay the DISC 2.73
 * Recovery fb0 ioctls; the mapping, offsets and pixels are real file I/O.
 * This library is never part of a device image or a RAM boot. */
#include <assert.h>
#include <errno.h>
#include <linux/fb.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

int ioctl(int fd, unsigned long op, ...) {
    enum { STRIDE = 1440, BYTES = STRIDE * 1080 };
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size != BYTES) {
        errno = ENOTTY;
        return -1;
    }
    va_list ap;
    va_start(ap, op);
    if (op == FBIOBLANK) {
        assert(va_arg(ap, int) == FB_BLANK_UNBLANK);
    } else if (op == FBIOGET_FSCREENINFO) {
        *va_arg(ap, struct fb_fix_screeninfo *) = (struct fb_fix_screeninfo){
            .line_length = STRIDE, .smem_len = BYTES};
    } else if (op == FBIOGET_VSCREENINFO) {
        *va_arg(ap, struct fb_var_screeninfo *) = (struct fb_var_screeninfo){
            .xres = 360, .yres = 360, .xres_virtual = 360, .yres_virtual = 1080,
            .bits_per_pixel = 32, .red = {16, 8, 0}, .green = {8, 8, 0}, .blue = {0, 8, 0}};
    } else if (op == FBIOPAN_DISPLAY) {
        const struct fb_var_screeninfo *v = va_arg(ap, struct fb_var_screeninfo *);
        assert(!v->xoffset && !v->yoffset);
        /* Stop the production binary at its first submission; the parent
         * checks every pixel and both unused pages after the process exits. */
        if (getenv("STOP_AT_FRAME")) _exit(0);
    } else {
        va_end(ap);
        errno = ENOTTY;
        return -1;
    }
    va_end(ap);
    return 0;
}
