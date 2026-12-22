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

static unsigned char main_image[BLOCK_SIZE_BYTES], recovery_image[BLOCK_SIZE_BYTES];

static void put(const char *path, const unsigned char *data) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, data, BLOCK_SIZE_BYTES) == BLOCK_SIZE_BYTES && !close(fd));
}

int main(void) {
    FILE *f = fopen(".build/recovery/sample.squashfs", "rb");
    assert(f && fread(main_image, 1, sizeof main_image, f) > 96 && !fclose(f));
    f = fopen(".build/recovery/sample-recovery.squashfs", "rb");
    assert(f && fread(recovery_image, 1, sizeof recovery_image, f) > 96 && !fclose(f));
    char dir[] = "/tmp/recovery-storage-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir) && !mkdir(CARD, 0700));
    struct listing files;
    assert(!mkdir(CARD "/" APP_FOLDER, 0700));
    put(CARD "/" RECOVERY_IMG, recovery_image);
    put(CARD "/innocent.squashfs", recovery_image);
    put(CARD "/renamed.mtd", recovery_image);
    put(CARD "/" APP_FOLDER "/OS.squashfs", main_image);
    put(CARD "/recovery-test.squashfs", main_image);
    put(CARD "/Alpha.SQUASHFS", main_image);
    put(CARD "/recovery-test.mtd", main_image);
    assert(!mkdir(CARD "/Zebra", 0700) && !mkdir(CARD "/.hidden", 0700));
    assert(!mkdir(CARD "/Zebra/Empty", 0700));
    assert(!symlink(APP_FOLDER "/OS.squashfs", CARD "/fake.squashfs"));
    assert(!symlink("Zebra", CARD "/escape") && !mkfifo(CARD "/pipe.squashfs", 0600));
    mounted = 1;
    assert(!list_files(&files, "", 0) && !mounted && files.count == 5);
    assert(files.entries[0].folder && !strcmp(files.entries[0].name, ".hidden"));
    assert(files.entries[1].folder && !strcmp(files.entries[1].name, APP_FOLDER));
    assert(files.entries[2].folder && !strcmp(files.entries[2].name, "Zebra"));
    assert(!files.entries[3].folder && !strcmp(files.entries[3].name, "Alpha.SQUASHFS"));
    assert(!files.entries[4].folder && !strcmp(files.entries[4].name, "recovery-test.squashfs"));
    free(files.entries);
    mounted = 1;
    assert(!list_files(&files, "", 1) && files.count == 4 && !strcmp(files.entries[3].name, "recovery-test.mtd"));
    free(files.entries);
    mounted = 1;
    assert(!list_files(&files, APP_FOLDER, 0) && files.count == 1 && !strcmp(files.entries[0].name, "OS.squashfs"));
    free(files.entries);
    mounted = 1;
    assert(!list_files(&files, "Zebra/Empty", 1) && !files.count && !mounted);
    mounted = 1;
    assert(list_files(&files, "escape/Empty", 0) && !mounted);
    mounted = 1;
    assert(list_files(&files, "Zebra/..", 0) && !mounted);
    assert(!rename(CARD, "old") && !mkdir(CARD, 0700));
    put(CARD "/New.SQUASHFS", main_image);
    assert(!mkdir(MAIN_BACKUPS, 0700));
    put(MAIN_BACKUPS "/invalid.squashfs", recovery_image);
    put(MAIN_BACKUPS "/0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef.squashfs", main_image);
    mounted = busy = 1;
    assert(list_files(&files, "", 0) && mounted);
    busy = 0;
    assert(!list_files(&files, "", 0) && !mounted && files.count == 2 && !strcmp(files.entries[1].name, "New.SQUASHFS"));
    free(files.entries);
    mounted = 1;
    assert(!list_files(&files, "mainos-backups", 1) && files.count == 1 && !strncmp(files.entries[0].name, "01234", 5));
    free(files.entries);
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
    for (unsigned i = 0; i < 300; ++i) {
        char file[64];
        snprintf(file, sizeof file, CARD "/image-%03u.squashfs", i);
        assert(!link(CARD "/New.SQUASHFS", file));
    }
    mounted = 1;
    assert(!list_files(&files, "", 0) && !mounted && files.count == 302);
    assert(!strcmp(files.entries[300].name, "image-299.squashfs"));
    free(files.entries);
    mounted = 1;
    assert(list_files(&files, "backup/SPL", BACKUP_SPL + 1) && files.missing && !mounted);
    assert(!mkdir(CARD "/backup", 0700));
    const char *const extensions[] = {".squashfs", ".squashfs", ".bin", ".ubifs", ".bin"};
    for (int i = 0; i < BACKUP_COUNT; ++i) {
        char folder[64], file[128], sidecar[160];
        snprintf(folder, sizeof folder, CARD "/%s", backup_folder[i]);
        assert(!mkdir(folder, 0700));
        snprintf(file, sizeof file, "%s/2026-12-22T09-54-00Z%s", folder, extensions[i]);
        put(file, i == BACKUP_MAIN ? main_image : recovery_image);
        snprintf(sidecar, sizeof sidecar, "%s.sha256.txt", file);
        put(sidecar, main_image);
        for (int filter = 0; filter <= BACKUP_COUNT; ++filter) {
            mounted = 1;
            assert(!list_files(&files, backup_folder[i], filter) && !mounted);
            assert(files.count == (filter == i + 1));
            if (files.count) assert(!strcmp(files.entries[0].name, strrchr(file, '/') + 1));
            free(files.entries);
        }
    }
    mounted = 1;
    assert(!list_files(&files, "backup", BACKUP_USERDATA + 1) && files.count == BACKUP_COUNT);
    for (int i = 0; i < BACKUP_COUNT; ++i) assert(files.entries[i].folder);
    free(files.entries);
    assert(!chdir("/") && !nftw(dir, remove_file, 8, FTW_PHYS | FTW_DEPTH));
    puts("SD: replacement, safe eject, filtering, listing bounds and log tail passed");
    return 0;
}
