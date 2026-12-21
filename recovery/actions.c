/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Compile the pinned engine once. Use its request codec, backup publication
 * and first-erase barrier verbatim, not a second on-device protocol. */
#include "session.c"
#include "actions.h"

#define SNAPSHOT_PREFIX (&(MAIN_BACKUPS "/")[sizeof CARD])

/* A loose snapshot has no trusted request size. Require exactly the span
 * the backup writer would have copied, not a padded partition dump. */
static const char *check_snapshot_span(const struct image *img) {
    unsigned char *block = malloc(BLOCK_SIZE_BYTES);
    if (!block) return "Out of memory";
    uint32_t span;
    const char *err = image_read_block(img, 0, block);
    if (!err) err = image_main_span(block, img->size, &span);
    free(block);
    if (!err && span != img->size) err = "Wrong OS backup size";
    return err;
}

static const char *open_selection(struct image *img, const struct request *req,
                                  const char *relative, int restore) {
    if (strlen(relative) >= sizeof req->path) return "Invalid card path";
    for (const unsigned char *p = (const unsigned char *)relative; *p; ++p)
        if (*p < 32 || *p == 127) return "Invalid card path";
    const char *base = strrchr(relative, '/');
    const char *parent = base ? CARD "/" APP_FOLDER : CARD;
    base = base ? base + 1 : relative;
    if (restore) {
        parent = MAIN_BACKUPS;
        if (strncmp(relative, SNAPSHOT_PREFIX, strlen(SNAPSHOT_PREFIX)) ||
            base != relative + strlen(SNAPSHOT_PREFIX) ||
            strspn(base, "0123456789abcdefABCDEF") != 64 ||
            strcmp(base + 64, ".squashfs")) return "Invalid OS backup path";
    } else if (!valid_path(relative)) {
        return "Invalid card path";
    }

    /* No intermediate symlink, including for the optional checksum. Pin the
     * directory for both opens and verify the selected card inode. The engine
     * retains the image fd and rechecks every block against the reviewed SHA. */
    int dir = open(parent, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (dir < 0) return "Cannot open card folder";
    struct stat card, selected, opened;
    char path[sizeof req->path + 32];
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
            if (strncasecmp(base, sha, 64) ||
                (img->size > MAIN_MAX && (img->size != req->backup_size ||
                                         memcmp(img->sha, req->backup_sha, SHA_LEN))))
                err = "Invalid OS backup";
        }
        if (!err) err = check_checksum(path, img->sha);
        if (!err) err = restore ? check_snapshot_span(img) : image_check_header(img);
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

const char *os_backup(unsigned char sha[SHA_LEN]) {
    struct request req = {0};
    enum install_state state = read_request(&req);
    if (state == RUNNING || state == INVALID_REQUEST) return "MainOS may be incomplete";
    struct nand *target = NULL;
    const char *err = check_power();
    if (!err) err = nand_open(&target, PART_MAIN, stderr);
    /* Standalone backups must fit a fresh v2 request when restored. */
    uint32_t size;
    if (!err) err = nand_main_size(target, &size);
    if (!err && size > MAIN_MAX) err = "MainOS too large to restore";
    if (!err) err = backup_main(target, &req);
    nand_close(target);
    if (!err) memcpy(sha, req.backup_sha, SHA_LEN);
    return err;
}

static const char *select_slot(struct nand *ota, int recovery) {
    const char *err = check_power();
    return err ? err : nand_flag(ota, recovery);
}

static const char *apply_selection(struct request *req, const char *relative, int restore,
                                   const unsigned char approved[SHA_LEN], uint64_t pinned_size) {
    struct image img;
    const char *err = open_selection(&img, req, relative, restore);
    if (err) return err;
    if (memcmp(approved, img.sha, SHA_LEN) || (pinned_size && img.size != pinned_size))
        err = "Image changed on SD";
    if (!err && restore && !pinned_size) err = check_rollback(req, &img);

    struct nand *target = NULL, *ota = NULL;
    if (!err) err = nand_open(&ota, PART_OTA, stderr);
    if (!err) err = nand_open(&target, PART_MAIN, stderr);
    if (!err) err = nand_fits(target, img.size);
    if (!err) err = check_power();
    if (!err && req->state == NO_REQUEST) {
        /* Manual approval never creates READY. v2 permits a basename but
         * not the backups directory; the digest identifies that snapshot. */
        memcpy(req->magic, "DISC-v2", 8);
        req->state = CHECKING;
        req->size = img.size;
        memcpy(req->sha, img.sha, SHA_LEN);
        strcpy(req->path, restore ? relative + strlen(SNAPSHOT_PREFIX) : relative);
        err = publish_request(req);
    }
    /* A replacement is volatile. Preserve the original retry identity and
     * never snapshot potentially partial NAND, even on legacy v1 retries. */
    if (!err && req->state != RUNNING) err = backup_main(target, req);
    /* PLAY can enter with the primary flag still set. Do this outside the
     * checkpoint: nand_flag and nand_flash share the NAND block buffers. */
    if (!err) err = select_slot(ota, 1);
    if (!err) err = nand_flash(target, &img, begin_main_erase, req);
    nand_close(target);
    close(img.fd);
    if (!err) err = image_check_written_main();
    if (!err) err = select_slot(ota, 0);
    if (!err) err = clear_request();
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

const char *os_boot_main(void) {
    enum install_state state = install_state();
    if (state == NO_REQUEST) return boot_slot(0);
    if (state == CHECKING || state == READY) return cancel_install();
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
