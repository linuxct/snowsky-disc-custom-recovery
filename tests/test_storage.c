/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <ftw.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#define CARD "card"
static int busy;
static int unmount_test(const char *where) {
    assert(!strcmp(where, CARD));
    if (!busy) return 0;
    errno = EBUSY;
    return -1;
}
#define umount unmount_test
#include "storage.c"

static int remove_file(const char *name, const struct stat *st, int type, struct FTW *info) {
    (void)st; (void)type; (void)info;
    return remove(name);
}

static void touch_file(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && !close(fd));
}

int main(void) {
    char dir[] = "/tmp/recovery-storage-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir) && !mkdir(CARD, 0700));
    struct listing files;
    assert(!mkdir(CARD "/" APP_FOLDER, 0700));
    touch_file(CARD "/" RECOVERY_IMG);
    touch_file(CARD "/" APP_FOLDER "/OS.squashfs");
    assert(!symlink(APP_FOLDER "/OS.squashfs", CARD "/fake.squashfs"));
    assert(!mkfifo(CARD "/pipe.squashfs", 0600));
    mounted = 1;
    assert(!list_files(&files, 0) && !mounted && files.count == 1);
    assert(!strcmp(files.path[0], APP_FOLDER "/OS.squashfs"));
    assert(!rename(CARD, "old") && !mkdir(CARD, 0700));
    touch_file(CARD "/New.SQUASHFS");
    assert(!mkdir(MAIN_BACKUPS, 0700));
    touch_file(MAIN_BACKUPS "/invalid.squashfs");
    touch_file(MAIN_BACKUPS "/0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef.squashfs");
    mounted = busy = 1;
    assert(list_files(&files, 0) && mounted);
    busy = 0;
    assert(!list_files(&files, 0) && !mounted && files.count == 1 && !strcmp(files.path[0], "New.SQUASHFS"));
    mounted = 1;
    assert(!list_files(&files, 1) && files.count == 1 && !strncmp(files.path[0], "mainos-backups/01234", 20));
    const char result[] = "NAND mtd0 mtd2 mtd4 /dev/mtdblock_bbt_ro2";
    char friendly[80];
    display_log(friendly, sizeof friendly, result, sizeof result - 1);
    assert(!strcmp(friendly, "NAND SPL MainOS Recovery MainOS"));
    char log[16];
    assert(!symlink("New.SQUASHFS", LOG_FILE));
    mounted = 1;
    assert(read_log(log, sizeof log) && !mounted && !unlink(LOG_FILE));
    FILE *out = fopen(LOG_FILE, "w");
    assert(out && fputs("older entry\nnewest\001entry\n", out) >= 0 && !fclose(out));
    mounted = 1;
    assert(!read_log(log, sizeof log) && !mounted && strstr(log, "newest?entry\n"));
    for (unsigned i = 0; i < FILE_LIMIT; ++i) {
        char file[64];
        snprintf(file, sizeof file, CARD "/image-%u.squashfs", i);
        touch_file(file);
    }
    mounted = 1;
    assert(list_files(&files, 0) && !mounted);
    assert(!chdir("/") && !nftw(dir, remove_file, 8, FTW_PHYS | FTW_DEPTH));
    puts("SD: replacement, safe eject, filtering, listing bounds and log tail passed");
    return 0;
}
