/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Use the pinned request codec and first-erase barrier verbatim. The
 * request still pins a rollback by size and SHA, never by card filename. */
#include "session.c"
#include "actions.h"
#include "card.h"
#include "snapshot.h"

#define SNAPSHOT_PREFIX (&(MAIN_BACKUPS "/")[sizeof CARD])

static const char *open_selection(struct image *img, const struct request *req,
                                  const char *relative, int restore) {
    char previous[BACKUP_PATH];
    if (!relative) {
        if (!restore || req->state != RUNNING || !req->backup_size) return "No previous MainOS";
        char hex[65];
        sha_text(req->backup_sha, hex);
        if (backup_find(BACKUP_MAIN, ".squashfs", hex, previous))
            snprintf(previous, sizeof previous, "mainos-backups/%s.squashfs", hex);
        relative = previous;
    }
    if (*relative == '/' || strlen(relative) >= PATH_MAX) return "Invalid card path";
    const char *slash = strrchr(relative, '/');
    const char *base = slash ? slash + 1 : relative;
    if (restore && backup_timestamp(base) && !strcmp(base + 20, ".squashfs")) {
        const char *err = backup_open(img, BACKUP_MAIN, relative);
        if (err) return err;
        if (img->size > MAIN_MAX && (req->backup_size != img->size ||
            memcmp(req->backup_sha, img->sha, SHA_LEN))) err = "Invalid OS backup";
        if (!err) err = inspect_main(img->fd, img->size, img, 1);
        if (err) close(img->fd);
        return err;
    }
    if (!strncasecmp(relative, "backup/", 7) ||
        (backup_timestamp(base) && req->state == NO_REQUEST)) return "Choose the matching backup";
    /* A v1/v2 applet request can name a digest-shaped install image.
     * Keep its approved path and digest, not the manual picker's grouping. */
    if (strlen(base) > NAME_MAX || (!candidate(base, restore) &&
        (restore || req->state == NO_REQUEST || strcmp(relative, req->path) || !valid_path(relative))))
        return "Invalid image name";
    /* Keep both image and checksum lookups relative to the verified folder. */
    int dir = card_folder(relative, slash ? (size_t)(slash - relative) : 0);
    if (dir < 0) return "Cannot open card folder";
    struct stat card, selected, opened;
    char path[NAME_MAX + 32];
    int n = snprintf(path, sizeof path, "/proc/self/fd/%d/%s", dir, base);
    if (n < 0 || (size_t)n >= sizeof path || lstat(CARD, &card) || !S_ISDIR(card.st_mode) ||
        fstatat(dir, base, &selected, AT_SYMLINK_NOFOLLOW) || !S_ISREG(selected.st_mode) ||
        selected.st_dev != card.st_dev) {
        close(dir);
        return "Not a regular card file";
    }
    /* Only a previously pinned RUNNING snapshot can exceed the v2 payload
     * limit. It does not replace the original request's path, size or SHA. */
    uint64_t limit = restore && req->backup_size > MAIN_MAX ? req->backup_size : MAIN_MAX;
    const char *err = image_open(img, path, limit);
    if (!err) {
        if (fstat(img->fd, &opened) || opened.st_dev != selected.st_dev ||
            opened.st_ino != selected.st_ino || opened.st_size != selected.st_size)
            err = "Selected file changed";
        if (!err && restore) {
            char sha[65];
            sha_text(img->sha, sha);
            if ((digest_name(base) && strncasecmp(base, sha, 64)) ||
                (img->size > MAIN_MAX && (img->size != req->backup_size ||
                                         memcmp(img->sha, req->backup_sha, SHA_LEN))))
                err = "Invalid OS backup";
        }
        if (!err) err = check_checksum(path, img->sha);
        if (!err) err = inspect_main(img->fd, img->size, img, restore);
        if (err) close(img->fd);
    }
    close(dir);
    return err;
}

/* A rollback after an erase is bound to the identity stored on userdata,
 * never to a checksum or filename supplied by the replacement SD card. */
static const char *check_rollback(const struct request *req, const struct image *img) {
    if (req->state == RUNNING && (!req->backup_size || img->size != req->backup_size ||
        memcmp(img->sha, req->backup_sha, SHA_LEN))) return "Not the previous MainOS";
    return NULL;
}

const char *os_review(const char *relative, int restore, unsigned char sha[SHA_LEN]) {
    struct request req = {0};
    if (read_request(&req) == INVALID_REQUEST) return "Invalid install request";
    struct image img;
    const char *err = open_selection(&img, &req, relative, restore);
    if (!err) {
        if (restore) err = check_rollback(&req, &img);
        if (!err) memcpy(sha, img.sha, SHA_LEN);
        close(img.fd);
    }
    return err;
}

struct main_copy {
    struct nand *target;
    uint32_t size;
};

static const char *copy_main(int fd, void *ctx) {
    struct main_copy *copy = ctx;
    return nand_backup(copy->target, fd, copy->size);
}

static const char *save_main(struct nand *target, struct request *req, int automatic) {
    const char *err = nand_main_size(target, &req->backup_size);
    if (!err && !automatic && req->backup_size > MAIN_MAX) return "MainOS too large to restore";
    if (!err) err = nand_backup_digest(target, req->backup_size, req->backup_sha);
    if (err) return err;
    if (automatic) {
        char hex[65], previous[BACKUP_PATH];
        sha_text(req->backup_sha, hex);
        if (!backup_find(BACKUP_MAIN, ".squashfs", hex, previous)) {
            fprintf(stderr, "Previous MainOS: verified %s\n", previous);
            return NULL;
        }
    }
    struct main_copy copy = {target, req->backup_size};
    return backup_save(BACKUP_MAIN, ".squashfs", req->backup_size, req->backup_sha, copy_main, &copy, NULL);
}

const char *os_backup(unsigned char sha[SHA_LEN]) {
    struct request req = {0};
    enum install_state state = read_request(&req);
    if (state == RUNNING || state == INVALID_REQUEST) return "MainOS may be incomplete";
    struct nand *target = NULL;
    const char *err = check_power();
    if (!err) err = nand_open(&target, PART_MAIN, stderr);
    if (!err) err = save_main(target, &req, 0);
    nand_close(target);
    if (!err) memcpy(sha, req.backup_sha, SHA_LEN);
    return err;
}

/* Read twice to detect an unstable volume. Never buffer a partition in RAM. */
struct snapshot {
    hash_ctx *hash;
    size_t size, limit;
    int fd;
    enum backup_target target;
};

const char *snapshot_append(struct snapshot *out, const void *buf, size_t size) {
    if (size > out->limit - out->size) return "Partition exceeds backup limit";
    if (hash_update(out->hash, buf, size)) return "Cannot hash backup";
    out->size += size;
    if (out->fd >= 0) {
        const unsigned char *p = buf;
        while (size) {
            ssize_t n = write(out->fd, p, size);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return "Cannot write SD backup";
            p += n;
            size -= n;
        }
    }
    return NULL;
}

static const char *archive_pass(struct snapshot *out, unsigned char sha[SHA_LEN]) {
    out->hash = hash_begin();
    if (!out->hash) return "Cannot start backup hash";
    out->size = 0;
    const char *err = out->target == BACKUP_RECOVERY ? read_recovery(out) : read_userdata(out);
    if (hash_end(out->hash, err ? NULL : sha) && !err) return "Cannot hash backup";
    return !err && !out->size ? "Empty backup" : err;
}

static const char *copy_archive(int fd, void *ctx) {
    struct snapshot *out = ctx;
    out->fd = fd;
    unsigned char sha[SHA_LEN];
    return archive_pass(out, sha);
}

const char *archive_backup(enum backup_target target, unsigned char sha[SHA_LEN]) {
    if (target != BACKUP_RECOVERY && target != BACKUP_USERDATA) return "Invalid backup target";
    if (install_state() != NO_REQUEST) return "OS installation pending";
    const char *err = check_power();
    int recovery = target == BACKUP_RECOVERY;
    struct snapshot out = {.fd = -1, .target = target, .limit = (recovery ? 25u : 83u) << 20};
    if (!err) err = archive_pass(&out, sha);
    if (err) return err;
    return backup_save(target, recovery ? ".squashfs" : ".ubifs", out.size, sha, copy_archive, &out, NULL);
}

static const char *select_slot(struct nand *ota, int recovery) {
    const char *err = check_power();
    return err ? err : nand_flag(ota, recovery);
}

/* The applet's v2 record permits a basename or APP_FOLDER/basename only.
 * Pin longer explorer paths by digest in that same checksummed record.
 * Only an idle manual selection can write the locator, never a retry. */
#define SOURCE_FILE STATE_DIR "/.disc-source"
#define SOURCE_KEY "@disc-source-"

static int is_locator(const char *path) {
    return !strncmp(path, SOURCE_KEY, sizeof SOURCE_KEY - 1) &&
           digest_name(path + sizeof SOURCE_KEY - 1);
}

static int source_key(char *key, size_t capacity, const char *path) {
    unsigned char sha[SHA_LEN];
    char hex[65];
    if (hash_block(path, strlen(path), sha)) return -1;
    sha_text(sha, hex);
    int n = snprintf(key, capacity, SOURCE_KEY "%s.squashfs", hex);
    return n < 0 || (size_t)n >= capacity ? -1 : 0;
}

static int read_source(const struct request *req, char path[PATH_MAX]) {
    int fd = open(SOURCE_FILE, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st;
    ssize_t n = fstat(fd, &st) || !S_ISREG(st.st_mode) ? -1 : read(fd, path, PATH_MAX);
    close(fd);
    if (n <= 0 || n >= PATH_MAX || n != st.st_size || memchr(path, 0, n)) return -1;
    path[n] = 0;
    char key[sizeof req->path];
    return source_key(key, sizeof key, path) || strcmp(key, req->path) ? -1 : 0;
}

static const char *remember_source(struct request *req, const char *path, int restore) {
    size_t n = strlen(path);
    if (!restore && n < sizeof req->path && valid_path(path) && !is_locator(path)) {
        strcpy(req->path, path);
        return NULL;
    }
    if (source_key(req->path, sizeof req->path, path)) return "Cannot hash image path";
    char tmp[] = SOURCE_FILE ".XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) return "Cannot stage image path";
    ssize_t written = write(fd, path, n);
    if (durable_close(fd) || written != (ssize_t)n || rename(tmp, SOURCE_FILE)) {
        unlink(tmp);
        return "Cannot save image path";
    }
    char check[PATH_MAX];
    if (flush_dir(STATE_DIR) || read_source(req, check)) return "Cannot verify image path";
    return NULL;
}

static const char *apply_selection(struct request *req, const char *relative, int restore,
                                   const unsigned char approved[SHA_LEN], uint64_t pinned_size) {
    struct image img;
    const char *err = open_selection(&img, req, relative, restore);
    if (err) return err;
    if (memcmp(approved, img.sha, SHA_LEN) || (pinned_size && img.size != pinned_size))
        err = "Image changed on SD";
    if (!err && restore && !pinned_size) err = check_rollback(req, &img);
    if (!err) err = image_nand_check(0);

    struct nand *target = NULL, *ota = NULL;
    if (!err) err = nand_open(&ota, PART_OTA, stderr);
    if (!err) err = nand_open(&target, PART_MAIN, stderr);
    if (!err) err = nand_fits(target, img.size);
    if (!err) err = check_power();
    if (!err && req->state == NO_REQUEST) {
        /* Manual approval never creates READY. */
        memcpy(req->magic, "DISC-v2", 8);
        req->state = CHECKING;
        req->size = img.size;
        memcpy(req->sha, img.sha, SHA_LEN);
        err = remember_source(req, relative, restore);
        if (!err) err = publish_request(req);
    }
    /* A replacement is volatile. Preserve the original retry identity and
     * never snapshot potentially partial NAND, even on legacy v1 retries. */
    if (!err && req->state != RUNNING) err = save_main(target, req, 1);
    /* PLAY can enter with the primary flag still set. Do this outside the
     * checkpoint: nand_flag and nand_flash share the NAND block buffers. */
    if (!err) err = select_slot(ota, 1);
    if (!err) err = nand_flash(target, &img, begin_main_erase, req);
    nand_close(target);
    close(img.fd);
    if (!err) err = image_check_written_main();
    if (!err) err = select_slot(ota, 0);
    if (!err) err = clear_request();
    if (!err && is_locator(req->path)) unlink(SOURCE_FILE);
    nand_close(ota);
    return err;
}

const char *os_apply(const char *relative, int restore, const unsigned char approved[SHA_LEN]) {
    struct request req = {0};
    enum install_state state = read_request(&req);
    if (state == INVALID_REQUEST || state == READY) return "Cannot replace install request";
    return apply_selection(&req, relative, restore, approved, 0);
}

const char *os_auto(const char *(*mount_sd)(void)) {
    struct request req;
    if (read_request(&req) != READY) return "No armed install";
    req.state = CHECKING;
    const char *err = publish_request(&req);
    if (!err) err = mount_sd();
    return err ? err : apply_selection(&req, req.path, 0, req.sha, req.size);
}

const char *os_retry(void) {
    struct request req;
    enum install_state state = read_request(&req);
    if (state != CHECKING && state != RUNNING) return "No interrupted install";
    if (is_locator(req.path)) {
        char path[PATH_MAX];
        if (read_source(&req, path)) return "Cannot verify image path";
        const char *base = strrchr(path, '/');
        const char *name = base ? base + 1 : path;
        int restore = candidate(name, 1) || backup_timestamp(name);
        return apply_selection(&req, path, restore, req.sha, req.size);
    }
    /* Never prefer a loose RETRY.SQUASHFS over the authorized file. A
     * manual restore can also resume by its own content-addressed name. */
    char sha[65];
    sha_text(req.sha, sha);
    if (!strncasecmp(req.path, sha, 64) && !strcmp(req.path + 64, ".squashfs")) {
        char path[sizeof CARD + sizeof req.path];
        snprintf(path, sizeof path, CARD "/%s", req.path);
        struct stat st;
        if (lstat(path, &st) && errno == ENOENT) {
            char snapshot[sizeof MAIN_BACKUPS + sizeof req.path];
            snprintf(snapshot, sizeof snapshot, "%s%s", SNAPSHOT_PREFIX, req.path);
            return apply_selection(&req, snapshot, 1, req.sha, req.size);
        }
    }
    return apply_selection(&req, req.path, 0, req.sha, req.size);
}

static const char *boot_slot(int recovery) {
    struct nand *ota = NULL;
    const char *err = nand_open(&ota, PART_OTA, stderr);
    if (!err) err = select_slot(ota, recovery);
    nand_close(ota);
    return err;
}

/* Userdata will be unavailable after unmount. An interrupted update must
 * return here, not to the vendor's automatic erase-on-mount-failure script. */
const char *guard_userdata_boot(int resuming) {
    if (!resuming && install_state() != NO_REQUEST) return "OS installation pending";
    return boot_slot(1);
}

const char *os_boot_main(void) {
    enum install_state state = install_state();
    if (state == NO_REQUEST) return boot_slot(0);
    if (state == CHECKING || state == READY) {
        const char *err = cancel_install();
        if (!err) unlink(SOURCE_FILE);
        return err;
    }
    return "MainOS may be incomplete";
}

const char *os_boot_recovery(void) {
    struct request req;
    if (read_request(&req) == READY) {
        /* A boot-only choice must not become consent to flash on restart. */
        req.state = CHECKING;
        const char *err = publish_request(&req);
        if (err) return err;
    }
    return boot_slot(1);
}
