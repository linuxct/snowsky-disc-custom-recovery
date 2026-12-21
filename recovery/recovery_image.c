/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Compile the pinned NAND engine once. The normal backup path takes an
 * exclusive boot view and flushes it, neither safe for the running root. */
#include "nand.c"
#include <endian.h>
#include <sys/statvfs.h>
#include "snapshot.h"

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
    else if (fstat(n->view, &dev) || stat("/", &root) || root.st_dev != dev.st_rdev ||
             statvfs("/", &fs) || !(fs.f_flag & ST_RDONLY))
        err = "Not the read-only Recovery root";
    else err = stream_recovery(n, out);
    nand_close(n);
    return err;
}
