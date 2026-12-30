/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Compile the pinned NAND engine once. Backups also work on the original
 * read-only root; only a verified handoff to RAM permits an exclusive write. */
#include "nand.c"
#include <endian.h>
#include <linux/magic.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include "actions.h"
#include "card.h"
#include "device.h"
#include "snapshot.h"
#include "stock-id.h"

static int ram_root(void) {
    struct statfs fs;
    struct stat root, marker;
    return !statfs("/", &fs) && fs.f_type == TMPFS_MAGIC && !stat("/", &root) &&
           !lstat("/.sdcr-ram", &marker) && S_ISDIR(marker.st_mode) && !marker.st_uid &&
           marker.st_dev == root.st_dev;
}

static const char *stream_recovery(struct nand *n, struct snapshot *out) {
    uint32_t span = BLOCK_SIZE_BYTES, size = 0;
    for (uint32_t pos = 0; pos < span; pos += BLOCK_SIZE_BYTES) {
        unsigned i = pos / BLOCK_SIZE_BYTES;
        const char *err = checked_read(n, n->view, i, source, BLOCK_SIZE_BYTES, "backup", NULL);
        if (!err) err = checked_read(n, n->raw, i, readback, BLOCK_SIZE_BYTES, "backup", NULL);
        if (err) return err;
        if (memcmp(source, readback, BLOCK_SIZE_BYTES)) return "Recovery views disagree";
        if (!pos) {
            /* Validate bytes_used against good capacity. Compare whole eraseblocks,
             * but keep only the original mksquashfs 4 KiB padding in the file. */
            err = image_main_span(source, n->count * BLOCK_SIZE_BYTES, &span);
            if (err) return err;
            uint64_t used;
            memcpy(&used, source + 40, sizeof used);
            size = (le64toh(used) + 4095) & ~4095u;
        }
        size_t len = size - pos;
        err = snapshot_append(out, source, len < BLOCK_SIZE_BYTES ? len : BLOCK_SIZE_BYTES);
        if (err) return err;
    }
    return scan_map(n, 0);
}

const char *read_recovery(struct snapshot *out) {
    struct nand *n;
    const char *err = open_target(&n, PART_RECOVERY, 1, stderr); /* read-only raw probe */
    if (err) return err;
    n->view = open("/dev/mtdblock_bbt_ro4", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
    struct stat dev, root;
    struct statvfs fs;
    if (n->view < 0 || !view_matches(n->view, targets[PART_RECOVERY].index))
        err = "Cannot open Recovery boot view";
    else if (!ram_root() && (fstat(n->view, &dev) || stat("/", &root) || root.st_dev != dev.st_rdev ||
                             statvfs("/", &fs) || !(fs.f_flag & ST_RDONLY)))
        err = "Not a Recovery root";
    else err = stream_recovery(n, out);
    nand_close(n);
    return err;
}

const char *recovery_check(const struct image *img) {
    /* Only the known FiiO prefix from image_open_backup can omit a tail.
     * Never write partition padding or accept a custom image by name alone. */
    if (img->size == RECOVERY_STOCK_BYTES) {
        char sha[65];
        sha_text(img->sha, sha);
        if (!strcmp(sha, RECOVERY_STOCK_SHA)) return image_check_header(img);
    }
    if (img->size > RECOV_MAX || img->file_size != img->size) return "Wrong Recovery backup size";
    return inspect_recovery(img);
}

static int incomplete;

int recovery_incomplete(void) {
    return incomplete;
}

static const char *before_recovery_erase(void *unused) {
    (void)unused;
    if (install_state() != NO_REQUEST) return "OS installation pending";
    const char *err = check_power();
    if (!err) incomplete = 1;
    return err;
}

const char *recovery_restore(const struct image *img) {
    if (!ram_root()) return "Recovery not running in RAM";
    if (install_state() != NO_REQUEST) return "OS installation pending";
    const char *err = recovery_check(img);
    if (!err) err = image_nand_check(1);
    if (!err) err = image_check_written_main();
    /* The selector shares the engine buffers with nand_flash: switch and
     * verify it outside the erase callback. Leave MainOS selected on retry. */
    struct nand *ota = NULL, *target = NULL;
    if (!err) err = nand_open(&ota, PART_OTA, stderr);
    if (!err) err = check_power();
    if (!err) err = nand_flag(ota, 0);
    nand_close(ota);
    if (!err) err = nand_open(&target, PART_RECOVERY, stderr);
    if (!err) err = nand_flash(target, img, before_recovery_erase, NULL);
    nand_close(target);
    /* Only a complete raw and direct boot-view verification clears a prior
     * failed attempt, including a retry needing no further erases. */
    if (!err) incomplete = 0;
    return err;
}
