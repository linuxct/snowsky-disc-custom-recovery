/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <endian.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "snapshot.h"

#define USERDATA_MTD "/sys/class/mtd/mtd7"
#define USERDATA_BYTES (83u << 20)
#define PAGE_BYTES 2048u
#define MIN_LEBS 17u

/* UBIFS uses an anonymous filesystem device, not the UBI character dev_t.
 * Match the open directory to mountinfo first; accept only the stock mount
 * form, never a path taken verbatim from the table or a volume name. */
static int mounted_ubi(dev_t fsdev) {
    FILE *f = fopen("/proc/self/mountinfo", "re");
    if (!f) return -1;
    char line[1024], device[32];
    snprintf(device, sizeof device, "%u:%u", major(fsdev), minor(fsdev));
    int found = -1;
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        strsep(&p, " "); /* mount ID */
        strsep(&p, " "); /* parent ID */
        char *dev = strsep(&p, " "), *root = strsep(&p, " "), *target = strsep(&p, " ");
        if (!p || !strchr(p, '\n')) { found = -1; break; }
        if (strcmp(target, STATE_DIR)) continue;
        char *source = strstr(p, " - ");
        unsigned n;
        if (found >= 0 || strcmp(root, "/") || strcmp(dev, device) ||
            (strncmp(p, "rw ", 3) && strncmp(p, "rw,", 3)) || !source ||
            sscanf(source, " - ubifs /dev/ubi%3u", &n) != 1) {
            found = -1;
            break;
        }
        char expected[64];
        int len = snprintf(expected, sizeof expected, " - ubifs /dev/ubi%u_0 rw,sync", n);
        if (strncmp(source, expected, len) || (source[len] != '\n' && source[len] != ',')) break;
        found = (int)n;
    }
    if (ferror(f)) found = -1;
    return fclose(f) ? -1 : found;
}

static int attribute(const char *dir, const char *name, char value[32]) {
    char path[96];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "re");
    if (!f) return 0;
    size_t n = fread(value, 1, 32, f);
    int ok = n > 1 && n < 32 && !ferror(f) && value[n - 1] == '\n' && !memchr(value, 0, n);
    if (ok) value[n - 1] = 0;
    return !fclose(f) && ok;
}

static int matches(const char *dir, const char *name, const char *expected) {
    char value[32];
    return attribute(dir, name, value) && !strcmp(value, expected);
}

/* Every size and count used here is positive and fits in nine digits. */
static unsigned number(const char *dir, const char *name) {
    char value[32];
    if (!attribute(dir, name, value)) return 0;
    size_t n = strspn(value, "0123456789");
    return n <= 9 && !value[n] ? strtoul(value, NULL, 10) : 0;
}

static int healthy(const char *vol) {
    return matches(vol, "corrupted", "0") && matches(vol, "upd_marker", "0");
}

static int volume_node(const char *vol, const struct stat *st) {
    char dev[32];
    snprintf(dev, sizeof dev, "%u:%u", major(st->st_rdev), minor(st->st_rdev));
    return S_ISCHR(st->st_mode) && major(st->st_rdev) && minor(st->st_rdev) == 1 &&
           matches(vol, "dev", dev);
}

static uint32_t le32(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return le32toh(v);
}

/* UBIFS common header: CRC32 starts after magic and CRC, no final XOR. */
static int valid_node(const unsigned char *buf, unsigned type, unsigned size) {
    if (le32(buf) != 0x06101831 || le32(buf + 16) != size || buf[20] != type) return 0;
    uint32_t crc = UINT32_MAX;
    for (unsigned i = 8; i < size; ++i) {
        crc ^= buf[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    }
    return crc == le32(buf + 4);
}

static int superblock(const unsigned char *buf, unsigned leb, unsigned count, const struct statfs *fs) {
    /* Linux 4.4 ubifs_statfs folds the two halves of the on-media UUID. */
    uint32_t id[] = {le32(buf + 108) ^ le32(buf + 116), le32(buf + 112) ^ le32(buf + 120)};
    unsigned used = le32(buf + 40), version = le32(buf + 80);
    return valid_node(buf, 6, 4096) && le32(buf + 32) == PAGE_BYTES && le32(buf + 36) == leb &&
           used >= MIN_LEBS && used <= count && used <= le32(buf + 44) &&
           version >= 3 && version <= 4 && !memcmp(id, &fs->f_fsid, sizeof id);
}

/* A dynamic volume exposes every reserved LEB, including unmapped space
 * (0xff). Neither statfs free space nor the UBIFS LEB count defines EOF. */
static const char *stream_volume(struct snapshot *out, int fd, unsigned leb, unsigned count,
                                 const struct statfs *fs) {
    unsigned char *buf = malloc(leb);
    if (!buf) return "Out of memory";
    const char *err = NULL;
    for (unsigned i = 0; !err && i < count; ++i) {
        if (read(fd, buf, leb) != (ssize_t)leb) err = "Cannot read userdata";
        else if ((!i && !superblock(buf, leb, count, fs)) ||
                 ((i == 1 || i == 2) && !valid_node(buf, 7, 512)))
            err = "Invalid userdata header";
        else err = snapshot_append(out, buf, leb);
    }
    if (!err && read(fd, buf, 1) != 0) err = "Unexpected userdata size";
    free(buf);
    return err;
}

static const char *read_volume(struct snapshot *out, int dir) {
    struct stat st;
    struct statfs fs;
    if (fstat(dir, &st) || fstatfs(dir, &fs) || fs.f_type != 0x24051905)
        return "Userdata not mounted";
    int n = mounted_ubi(st.st_dev);
    if (n < 0) return "Unexpected userdata mount";
    char ubi[48], vol[48], node[32];
    snprintf(ubi, sizeof ubi, "/sys/class/ubi/ubi%d", n);
    snprintf(vol, sizeof vol, "/sys/class/ubi/ubi%d_0", n);
    snprintf(node, sizeof node, "/dev/ubi%d_0", n);
    if (!matches(ubi, "mtd_num", "7") || !matches(USERDATA_MTD, "name", "userdata") ||
        number(USERDATA_MTD, "size") != USERDATA_BYTES || number(USERDATA_MTD, "offset") != (173u << 20) ||
        number(USERDATA_MTD, "erasesize") != BLOCK_SIZE_BYTES ||
        number(USERDATA_MTD, "writesize") != PAGE_BYTES || number(ubi, "min_io_size") != PAGE_BYTES)
        return "Unexpected userdata partition";
    unsigned leb = number(vol, "usable_eb_size"), count = number(vol, "reserved_ebs");
    if (leb < 15 * 1024 || leb >= BLOCK_SIZE_BYTES || leb % PAGE_BYTES ||
        count < MIN_LEBS || count >= USERDATA_BYTES / BLOCK_SIZE_BYTES ||
        number(vol, "data_bytes") != count * leb || !matches(vol, "type", "dynamic") || !healthy(vol))
        return "Invalid userdata volume";
    if (lstat(node, &st) || !volume_node(vol, &st)) return "Wrong userdata device";
    int fd = open(node, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY);
    if (fd < 0) return "Cannot open userdata";
    const char *err;
    if (fstat(fd, &st) || !volume_node(vol, &st)) err = "Wrong userdata device";
    else if (syncfs(dir)) err = "Cannot sync userdata";
    else err = stream_volume(out, fd, leb, count, &fs);
    if (!err && !healthy(vol)) err = "Userdata volume changed";
    if (close(fd) && !err) err = "Cannot close userdata";
    return err;
}

const char *read_userdata(struct snapshot *out) {
    int dir = open(STATE_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) return "Userdata not mounted";
    const char *err = read_volume(out, dir);
    if (close(dir) && !err) err = "Cannot close userdata";
    return err;
}
