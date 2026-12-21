/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Linux 4.4 passes the quoted argument after -- to /bin/sh as one string.
 * Run only the selected root's display test, never linuxrc, the updater, or
 * SD scripts. cmd_fb rectangles are in the panel's rotated coordinates. */
#define PANEL(root, scale, right) \
    "console=ttyS3,115200n8 mem=128M@0x0 flashtype=nand " \
    "root=/dev/mtdblock_bbt_ro" #root " rootfstype=squashfs ro devtmpfs.mount=1 " \
    "panic=0 init=/bin/sh -- -c \"" \
    "export PATH=/bin:/usr/bin;exec </dev/null >/dev/null 2>&1;" \
    "mount -t sysfs sysfs /sys;f=/dev/fb0;cmd_fb enable $f;" \
    "echo 25 >/sys/class/backlight/backlight/brightness;" \
    "cmd_fb clear $f color=ff0c1420;s=" #scale ";x=" #right ";" \
    "r(){ cmd_fb draw_rect $f x=$((x-s*($1+$3))) y=$((180+s*7/2-s*($2+$4))) " \
    "width=$(($3*s)) height=$(($4*s)) color=ffffffff; };"

/* 5x7 glyphs: r left top width height. */
#define NEXT_GLYPH "x=$((x-6*s));"
#define GLYPH_R "r 0 0 1 7;r 1 0 3 1;r 4 1 1 2;r 1 3 3 1;r 2 4 1 1;r 3 5 1 1;r 4 6 1 1;"
#define GLYPH_A "r 0 1 1 6;r 4 1 1 6;r 1 0 3 1;r 1 3 3 1;"
#define GLYPH_M "r 0 0 1 7;r 4 0 1 7;r 1 1 1 1;r 2 2 1 1;r 3 1 1 1;"
#define GLYPH_I "r 0 0 5 1;r 2 1 1 5;r 0 6 5 1;"
#define GLYPH_N "r 0 0 1 7;r 4 0 1 7;r 1 2 1 1;r 2 3 1 1;r 3 4 1 1;"
#define GLYPH_E "r 0 0 1 7;r 1 0 4 1;r 1 3 3 1;r 1 6 4 1;"
#define GLYPH_C "r 0 1 1 5;r 1 0 4 1;r 1 6 4 1;"

/* A stale frame is not proof of a running userspace. */
#define HEARTBEAT \
    "while :;do for c in ff38ed91 ff378aff;do " \
    "cmd_fb draw_rect $f x=124 y=84 width=112 height=16 color=$c;" \
    "cmd_fb display $f;sleep 2;done;done\""

#ifdef TRACE_UI
/* Diagnostic kernel entry only. No init, OTA, UBI attach or SD execution.
 * The RAM archive is authenticated before unpacking. A yellow panel means
 * the archive could not be loaded, red means the trace could not be saved. */
static const char recovery_args[] =
    "console=ttyS3,115200n8 mem=128M@0x0 flashtype=nand "
    "root=/dev/mtdblock_bbt_ro4 rootfstype=squashfs ro devtmpfs.mount=1 "
    "panic=0 init=/bin/sh -- -c \""
    "export PATH=/bin:/sbin:/usr/bin:/usr/sbin;exec </dev/null >/dev/null 2>&1;"
    "mount -t proc proc /proc;mount -t sysfs sysfs /sys;mount -t tmpfs tmpfs /tmp;"
    "cd /tmp;f=/dev/fb0;cmd_fb enable $f;echo 25 >/sys/class/backlight/backlight/brightness;"
    "c=ffffbc30;dd if=/dev/mem of=t bs=1024 skip=65536 count=32;"
    "if echo '" TRACE_UI "  t'|sha256sum -c - && tar -xf t;then "
    "sh trace_ui.sh && c=ff188050 || c=ff9a1820;fi;"
    "cmd_fb clear $f color=$c;cmd_fb display $f;while :;do sleep 60;done\"";
#elif defined(BOOT_AUTO)
static const char main_args[] = PANEL(2, 12, 318)
    GLYPH_M NEXT_GLYPH GLYPH_A NEXT_GLYPH GLYPH_I NEXT_GLYPH GLYPH_N HEARTBEAT;
static const char recovery_args[] = PANEL(4, 16, 316)
    GLYPH_R NEXT_GLYPH GLYPH_E NEXT_GLYPH GLYPH_C HEARTBEAT;
_Static_assert(sizeof main_args <= 1024, "MainOS test command line too long");
#else
static const char recovery_args[] = PANEL(4, 16, 316)
    GLYPH_R NEXT_GLYPH GLYPH_A NEXT_GLYPH GLYPH_M HEARTBEAT;
#endif
_Static_assert(sizeof recovery_args <= 1024, "recovery test command line too long");
