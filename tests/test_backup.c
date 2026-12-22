/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <assert.h>
#include <ftw.h>
#include <stdlib.h>
#include <time.h>
#define CARD "card"
static time_t clock_sample(time_t *unused) {
    assert(!unused);
    struct tm utc = {.tm_year = 126, .tm_mon = 11, .tm_mday = 22, .tm_hour = 9, .tm_min = 54};
    return timegm(&utc);
}
#define time clock_sample
#include "backup.c"
#undef time

#define FIRST "2026-12-22T09-54-00Z.ubifs"
#define FOLDER CARD "/backup/userdata/"
static const char *copy(int fd, void *data) {
    return write(fd, data, 4) == 4 ? NULL : "copy failed";
}
static int cleanup(const char *file, const struct stat *st, int type, struct FTW *info) {
    (void)st; (void)type; (void)info;
    return remove(file);
}

int main(void) {
    char dir[] = "/tmp/sdcr-pairs-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir) && !mkdir(CARD, 0700));
    assert(!setenv("TZ", "UTC+8", 1));
    tzset();
    unsigned char sha[SHA_LEN];
    char hex[65], path[BACKUP_PATH], found[BACKUP_PATH], record[128];
    assert(!hash_block("data", 4, sha));
    sha_text(sha, hex);
    assert(!symlink("..", CARD "/backup"));
    assert(backup_save(BACKUP_USERDATA, ".ubifs", 4, sha, copy, "data", NULL));
    assert(!unlink(CARD "/backup"));
    assert(backup_save(BACKUP_USERDATA, ".ubifs", 4, sha, copy, "nope", NULL));
    assert(!backup_save(BACKUP_USERDATA, ".ubifs", 4, sha, copy, "data", path));
    assert(!strcmp(path, "backup/userdata/" FIRST));
    FILE *f = fopen(FOLDER FIRST BACKUP_SUFFIX, "r");
    assert(f && fgets(record, sizeof record, f) && fgetc(f) == EOF && !fclose(f));
    assert(!strncmp(record, hex, 64) && !strcmp(record + 64, "  " FIRST "\n"));
    struct image img;
    char kernel[BACKUP_PATH];
    assert(!backup_save(BACKUP_RECOVERY_KERNEL, ".bin", 4, sha, copy, "data", kernel));
    assert(!strcmp(kernel, "backup/RecoveryKernel/2026-12-22T09-54-00Z.bin"));
    assert(!backup_find(BACKUP_RECOVERY_KERNEL, ".bin", hex, found) && !strcmp(found, kernel));
    assert(!backup_open(&img, BACKUP_RECOVERY_KERNEL, kernel) && !close(img.fd));
    assert(backup_open(&img, BACKUP_SPL, kernel));
    assert(backup_open(&img, BACKUP_RECOVERY, kernel));
    assert(backup_save(BACKUP_RECOVERY_KERNEL, ".mtd", 4, sha, copy, "data", NULL));
    assert(backup_save(BACKUP_RECOVERY_KERNEL, ".bin", (8u << 20) + 1, sha, copy, "data", NULL));
    assert(!backup_open(&img, BACKUP_USERDATA, path) && !close(img.fd));
    assert(backup_open(&img, BACKUP_RECOVERY, path));
    assert(backup_open(&img, BACKUP_USERDATA, "backup/../backup/userdata/" FIRST));
    assert(!link(FOLDER FIRST BACKUP_SUFFIX, FOLDER "2026-12-22T09-54-01Z.ubifs" BACKUP_SUFFIX));
    assert(!backup_save(BACKUP_USERDATA, ".ubifs", 4, sha, copy, "data", found));
    assert(!strcmp(found, "backup/userdata/2026-12-22T09-54-02Z.ubifs"));
    assert(!backup_find(BACKUP_USERDATA, ".ubifs", hex, found) && strcmp(found, path));
    /* A newer broken pair must not hide an older intact one. */
    assert(!truncate(FOLDER "2026-12-22T09-54-02Z.ubifs", 2));
    assert(!backup_find(BACKUP_USERDATA, ".ubifs", hex, found) && !strcmp(found, path));
    assert(!rename(FOLDER FIRST BACKUP_SUFFIX, "held"));
    assert(backup_open(&img, BACKUP_USERDATA, path));
    assert(backup_find(BACKUP_USERDATA, ".ubifs", hex, found) && !found[0]);
    assert(!symlink("../../../held", FOLDER FIRST BACKUP_SUFFIX));
    assert(backup_open(&img, BACKUP_USERDATA, path));
    assert(!unlink(FOLDER FIRST BACKUP_SUFFIX) && !rename("held", FOLDER FIRST BACKUP_SUFFIX));
    assert(!mkdir(CARD "/elsewhere", 0700));
    assert(!rename(FOLDER FIRST, CARD "/elsewhere/" FIRST));
    assert(!rename(FOLDER FIRST BACKUP_SUFFIX, CARD "/elsewhere/" FIRST BACKUP_SUFFIX));
    assert(!backup_open(&img, BACKUP_USERDATA, "elsewhere/" FIRST) && !close(img.fd));
    assert(!truncate(CARD "/elsewhere/" FIRST BACKUP_SUFFIX, 64));
    assert(backup_open(&img, BACKUP_USERDATA, "elsewhere/" FIRST));
    assert(!mkdir(CARD "/userdata-backups", 0700));
    snprintf(path, sizeof path, "userdata-backups/%s.ubifs", hex);
    int card = card_folder("", 0);
    assert(card >= 0 && !renameat(AT_FDCWD, CARD "/elsewhere/" FIRST, card, path));
    assert(!backup_open(&img, BACKUP_USERDATA, path) && !close(img.fd));
    int fd = openat(card, path, O_WRONLY);
    assert(fd >= 0 && !copy(fd, "oops") && !close(fd) && !close(card));
    assert(backup_open(&img, BACKUP_USERDATA, path));
    assert(!chdir("/") && !nftw(dir, cleanup, 8, FTW_DEPTH | FTW_PHYS));
    puts("UTC names, no-clobber pairs, moved files, SHA-256 and legacy lookup passed");
    return 0;
}
