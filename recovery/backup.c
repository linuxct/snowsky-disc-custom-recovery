/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <time.h>
#include "backup.h"
#include "card.h"

const char *const backup_folder[BACKUP_COUNT] = {
    [BACKUP_MAIN] = "backup/MainOS", [BACKUP_RECOVERY] = "backup/Recovery",
    [BACKUP_SPL] = "backup/SPL", [BACKUP_USERDATA] = "backup/userdata",
    [BACKUP_RECOVERY_KERNEL] = "backup/RecoveryKernel"
};
static const unsigned limits[BACKUP_COUNT] = {
    [BACKUP_MAIN] = MAX_BLOCKS * BLOCK_SIZE_BYTES, [BACKUP_RECOVERY] = 25u << 20,
    [BACKUP_SPL] = 2u << 20, [BACKUP_USERDATA] = 83u << 20,
    [BACKUP_RECOVERY_KERNEL] = 8u << 20
};

int backup_timestamp(const char *name) {
    static const char pattern[] = "0000-00-00T00-00-00Z.";
    for (unsigned i = 0; pattern[i]; ++i)
        if (pattern[i] == '0' ? name[i] < '0' || name[i] > '9' : name[i] != pattern[i]) return 0;
    return 1;
}

static int extension_ok(enum backup_target target, const char *ext) {
    switch (target) {
    case BACKUP_MAIN: return !strcmp(ext, ".squashfs");
    case BACKUP_RECOVERY: return !strcmp(ext, ".squashfs") || !strcmp(ext, ".mtd");
    case BACKUP_SPL:
    case BACKUP_RECOVERY_KERNEL: return !strcmp(ext, ".bin");
    case BACKUP_USERDATA: return !strcmp(ext, ".ubifs");
    default: return 0;
    }
}

int backup_candidate(enum backup_target target, const char *folder, const char *name) {
    if ((unsigned)target >= BACKUP_COUNT) return 0;
    for (unsigned i = 0; i < BACKUP_COUNT; ++i)
        if (!strcasecmp(folder, backup_folder[i]) && i != (unsigned)target) return 0;
    if (target == BACKUP_RECOVERY_KERNEL && strcasecmp(folder, backup_folder[target])) return 0;
    if (backup_timestamp(name)) return extension_ok(target, name + 20);
    if (!strcasecmp(folder, backup_folder[target])) return 0;
    /* Old root-level rescue copies have no sidecar. Their consumers must
     * require an independent, built-in image pin, not trust the filename. */
    if (target == BACKUP_SPL) return !*folder && (!strcmp(name, "stock-spl.bin") || !strcmp(name, "custom-spl.bin"));
    if (target == BACKUP_RECOVERY && !*folder) return !strcmp(name, "recovery-backup.mtd");
    if (target == BACKUP_MAIN) return strncmp(folder, "backup/", 7) && candidate(name, 1);
    if (!digest_name(name) || !extension_ok(target, name + 64)) return 0;
    return !strcmp(folder, target == BACKUP_RECOVERY ? "recovery-backups" : "userdata-backups");
}

/* The canonical sha256sum record binds the basename, not an absolute path.
 * It detects corruption. It is not proof of who created the image. */
static int checksum(int dir, const char *name, const char *hex, int create) {
    char path[64], line[112], actual[sizeof line];
    int n = snprintf(path, sizeof path, "%s" BACKUP_SUFFIX, name);
    if (n < 0 || (size_t)n >= sizeof path) return -1;
    n = snprintf(line, sizeof line, "%s  %s\n", hex, name);
    if (n <= 0 || (size_t)n >= sizeof line) return -1;
    int flags = create ? O_WRONLY | O_CREAT | O_EXCL : O_RDONLY;
    int fd = openat(dir, path, flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY, 0600);
    if (fd < 0) return -1;
    struct stat st;
    int ok = create ? write(fd, line, n) == n && !fsync(fd) :
        !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == n &&
        read(fd, actual, sizeof actual) == n && !memcmp(actual, line, n);
    if (close(fd)) ok = 0;
    if (!ok && create) unlinkat(dir, path, 0);
    return ok ? 0 : -1;
}

static const char *open_at(struct image *img, int dir, const char *name, enum backup_target target,
                           int dated) {
    char path[NAME_MAX + 32], hex[65];
    struct stat st, root;
    if (fstat(dir, &root) || fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) ||
        !S_ISREG(st.st_mode) || root.st_dev != st.st_dev) return "Not a regular backup";
    snprintf(path, sizeof path, "/proc/self/fd/%d/%s", dir, name);
    const char *err = image_open(img, path, limits[target]);
    if (err) return err;
    struct stat opened;
    sha_text(img->sha, hex);
    if (fstat(img->fd, &opened) || opened.st_ino != st.st_ino || opened.st_dev != st.st_dev ||
        opened.st_size != st.st_size) err = "Backup changed";
    else if (dated && checksum(dir, name, hex, 0)) err = "Missing or wrong SHA-256";
    else if (!dated && digest_name(name) && strncasecmp(name, hex, 64)) err = "Backup SHA-256 mismatch";
    if (!err && target == BACKUP_MAIN) err = image_check_header(img);
    if (err) { close(img->fd); img->fd = -1; }
    return err;
}

const char *backup_open(struct image *img, enum backup_target target, const char *relative) {
    const char *slash = strrchr(relative, '/'), *name = slash ? slash + 1 : relative;
    size_t n = slash ? (size_t)(slash - relative) : 0;
    char folder[PATH_MAX];
    if (*relative == '/' || n >= sizeof folder || strlen(name) > NAME_MAX) return "Invalid backup path";
    memcpy(folder, relative, n);
    folder[n] = 0;
    if (!backup_candidate(target, folder, name)) return "Wrong backup type";
    int dir = card_folder(folder, n);
    if (dir < 0) return "Cannot open backup folder";
    const char *err = open_at(img, dir, name, target, backup_timestamp(name));
    close(dir);
    return err;
}

/* The transaction records a digest, not a removable card path. Only hash
 * files with matching sidecars, and never let a newer unrelated image win. */
const char *backup_find(enum backup_target target, const char *extension,
                        const char *sha_hex, char relative[BACKUP_PATH]) {
    relative[0] = 0;
    if (!extension_ok(target, extension)) return "Wrong backup type";
    const char *folder = backup_folder[target];
    int fd = card_folder(folder, strlen(folder));
    if (fd < 0) return "No backup folder";
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return "Cannot read backups"; }
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { if (errno) relative[0] = 0; break; }
        const char *name = entry->d_name;
        if (!backup_timestamp(name) || strcmp(name + 20, extension) ||
            (*relative && strcmp(name, strrchr(relative, '/') + 1) <= 0) || checksum(fd, name, sha_hex, 0)) continue;
        struct image img;
        if (open_at(&img, fd, name, target, 1)) continue;
        close(img.fd);
        char hex[65];
        sha_text(img.sha, hex);
        if (!strcmp(sha_hex, hex)) snprintf(relative, BACKUP_PATH, "%s/%.32s", folder, name);
    }
    closedir(dir);
    return *relative ? NULL : "No matching verified backup";
}

static int subfolder(int parent, const char *name) {
    struct stat root, st;
    if (mkdirat(parent, name, 0700) && errno != EEXIST) return -1;
    int fd = openat(parent, name, O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
    if (fd >= 0 && (fstat(parent, &root) || fstat(fd, &st) || root.st_dev != st.st_dev || fsync(parent))) {
        close(fd);
        return -1;
    }
    return fd;
}

static int create_folder(const char *folder) {
    int card = card_folder("", 0);
    if (card < 0) return -1;
    int root = subfolder(card, "backup");
    close(card);
    if (root < 0) return -1;
    int dir = subfolder(root, folder + sizeof "backup");
    close(root);
    return dir;
}

/* Reserve a fresh name without replacing either member of a pair. The
 * checksum is published last; a power cut can never commit a partial copy. */
static int reserve(int dir, const char *ext, char name[32]) {
    time_t now = time(NULL);
    if (now < 0) return -1;
    for (int i = 0; i < 60; ++i) {
        struct tm utc;
        if (!gmtime_r(&now, &utc) || strftime(name, 32, "%Y-%m-%dT%H-%M-%SZ", &utc) != 20) return -1;
        strcat(name, ext);
        char sidecar[64];
        snprintf(sidecar, sizeof sidecar, "%s" BACKUP_SUFFIX, name);
        struct stat st;
        if (fstatat(dir, sidecar, &st, AT_SYMLINK_NOFOLLOW)) {
            if (errno != ENOENT) return -1;
            int fd = openat(dir, name, O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
            if (fd >= 0 || errno != EEXIST) return fd;
        }
        /* Coarse or reset RTC: use the next free UTC second, never truncate. */
        if (now >= INT32_MAX) break;
        ++now;
    }
    return -1;
}

const char *backup_save(enum backup_target target, const char *extension, uint64_t size,
                        const unsigned char sha[SHA_LEN], const char *(*write_copy)(int fd, void *ctx),
                        void *ctx, char *relative) {
    if (!extension_ok(target, extension) || !size || size > limits[target]) return "Invalid backup size or type";
    const char *folder = backup_folder[target];
    int dir = create_folder(folder);
    if (dir < 0) return "Cannot create backup folder";
    char name[32], hex[65];
    int fd = reserve(dir, extension, name);
    if (fd < 0) { close(dir); return "Cannot create SD backup"; }
    sha_text(sha, hex);
    fprintf(stderr, "Backup %s/%s: bytes=%llu sha256=%s\n", folder, name, (unsigned long long)size, hex);
    const char *err = write_copy(fd, ctx);
    if (!err && fsync(fd)) err = "Cannot sync SD backup";
    if (close(fd) && !err) err = "Cannot close backup";
    struct image img;
    if (!err) err = open_at(&img, dir, name, target, 0);
    if (!err) {
        if (img.size != size || memcmp(img.sha, sha, SHA_LEN)) err = "Backup SHA-256 mismatch";
        close(img.fd);
    }
    if (!err && checksum(dir, name, hex, 1)) err = "Cannot save checksum";
    if (err) unlinkat(dir, name, 0);
    else if (fsync(dir) || syncfs(dir) || checksum(dir, name, hex, 0)) err = "Cannot verify SD backup";
    if (!err && relative) snprintf(relative, BACKUP_PATH, "%s/%s", folder, name);
    close(dir);
    return err;
}
