/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <mtd/ubi-user.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "device.h"
#include "snapshot.h"

#define USERDATA_MTD "/sys/class/mtd/mtd7"
#define USERDATA_BYTES (83u << 20)
#define PAGE_BYTES 2048u
#define MIN_LEBS 17u
#define UBI_CLASS "/sys/class/ubi"
#define VALUE_SIZE (UBI_MAX_VOLUME_NAME + 2)
#define NO_MOUNT (-2)

struct volume {
    int n;
    char ubi[48], vol[48], ctrl[32], node[32], name[VALUE_SIZE];
    unsigned leb, count;
    dev_t dev;
};

/* From unmount until a verified remount, even a failed sysfs read must
 * not send the UI back to normal installation or boot selection. */
static int offline;

/* UBIFS uses an anonymous filesystem device, not the UBI character dev_t.
 * Match the open directory to mountinfo first; accept only the stock mount
 * form, never a path taken verbatim from the table or a volume name. */
static int mounted_ubi(dev_t fsdev) {
    FILE *f = fopen("/proc/self/mountinfo", "re");
    if (!f) return -1;
    char line[1024], device[32];
    snprintf(device, sizeof device, "%u:%u", major(fsdev), minor(fsdev));
    int found = NO_MOUNT, root_seen = 0;
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        strsep(&p, " "); /* mount ID */
        strsep(&p, " "); /* parent ID */
        char *dev = strsep(&p, " "), *root = strsep(&p, " "), *target = strsep(&p, " ");
        if (!p || !strchr(p, '\n')) { found = -1; break; }
        char *source = strstr(p, " - ");
        if (!source) { found = -1; break; }
        if (strcmp(target, STATE_DIR)) {
            if (!strcmp(target, "/")) root_seen = 1;
            if (!strncmp(source, " - ubifs ", 9)) { found = -1; break; }
            continue;
        }
        unsigned n;
        if (!fsdev || found >= 0 || strcmp(root, "/") || strcmp(dev, device) ||
            (strncmp(p, "rw ", 3) && strncmp(p, "rw,", 3)) ||
            sscanf(source, " - ubifs /dev/ubi%3u", &n) != 1) {
            found = -1;
            break;
        }
        char expected[64];
        int len = snprintf(expected, sizeof expected, " - ubifs /dev/ubi%u_0 rw,sync", n);
        if (strncmp(source, expected, len) || (source[len] != '\n' && source[len] != ',')) {
            found = -1;
            break;
        }
        found = (int)n;
    }
    if (ferror(f) || (found == NO_MOUNT && !root_seen)) found = -1;
    return fclose(f) ? -1 : found;
}

static int attribute(const char *dir, const char *name, char value[VALUE_SIZE]) {
    char path[96];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "re");
    if (!f) return 0;
    size_t n = fread(value, 1, VALUE_SIZE, f);
    int ok = n > 1 && n < VALUE_SIZE && !ferror(f) && value[n - 1] == '\n' && !memchr(value, 0, n);
    if (ok) value[n - 1] = 0;
    return !fclose(f) && ok;
}

static int matches(const char *dir, const char *name, const char *expected) {
    char value[VALUE_SIZE];
    return attribute(dir, name, value) && !strcmp(value, expected);
}

/* Every size and count used here is positive and fits in nine digits. */
static unsigned number(const char *dir, const char *name) {
    char value[VALUE_SIZE];
    if (!attribute(dir, name, value)) return 0;
    size_t n = strspn(value, "0123456789");
    return n <= 9 && !value[n] ? strtoul(value, NULL, 10) : 0;
}

static int healthy(const char *vol) {
    return matches(vol, "corrupted", "0") && matches(vol, "upd_marker", "0");
}

/* Not all vendor kernels export ro_mode. A normal restore also requires a
 * verified rw mount; UBI itself enforces RO at rename and volume update. */
static int writable_ubi(const char *ubi) {
    char value[VALUE_SIZE];
    errno = 0;
    return attribute(ubi, "ro_mode", value) ? !strcmp(value, "0") : errno == ENOENT;
}

static int normal_name(const char *name) {
    return !strcmp(name, "user_data") || !strcmp(name, "userdata");
}

static const char *guarded_name(const char *name) {
    if (strncmp(name, "sdcr-", 5) || strspn(name + 5, "0123456789abcdef") != 64 ||
        name[69] != '-' || !normal_name(name + 70)) return NULL;
    return name + 70;
}

static int device_node(const struct volume *v, int ctrl, const struct stat *st) {
    char dev[32];
    snprintf(dev, sizeof dev, "%u:%u", major(st->st_rdev), minor(st->st_rdev));
    return S_ISCHR(st->st_mode) && major(st->st_rdev) == major(v->dev) &&
           minor(st->st_rdev) == (ctrl ? 0u : 1u) && matches(ctrl ? v->ubi : v->vol, "dev", dev);
}

static const char *volume_info(struct volume *v, int n) {
    v->n = n;
    snprintf(v->ubi, sizeof v->ubi, UBI_CLASS "/ubi%d", n);
    snprintf(v->vol, sizeof v->vol, UBI_CLASS "/ubi%d_0", n);
    snprintf(v->node, sizeof v->node, "/dev/ubi%d_0", n);
    snprintf(v->ctrl, sizeof v->ctrl, "/dev/ubi%d", n);
    if (!matches(v->ubi, "mtd_num", "7") || !matches(USERDATA_MTD, "name", "userdata") ||
        number(USERDATA_MTD, "size") != USERDATA_BYTES || number(USERDATA_MTD, "offset") != (173u << 20) ||
        number(USERDATA_MTD, "erasesize") != BLOCK_SIZE_BYTES ||
        number(USERDATA_MTD, "writesize") != PAGE_BYTES || number(v->ubi, "min_io_size") != PAGE_BYTES)
        return "Unexpected userdata partition";
    v->leb = number(v->vol, "usable_eb_size");
    v->count = number(v->vol, "reserved_ebs");
    /* A rename to another volume's name removes that volume. Only ever
     * accept the single-volume DISC layout, including on guard release. */
    if (!matches(v->ubi, "volumes_count", "1") || !writable_ubi(v->ubi) ||
        !matches(v->vol, "type", "dynamic") || !matches(v->vol, "alignment", "1") ||
        (v->leb != BLOCK_SIZE_BYTES - 2 * PAGE_BYTES && v->leb != BLOCK_SIZE_BYTES - PAGE_BYTES) ||
        number(v->ubi, "eraseblock_size") != v->leb ||
        v->count < MIN_LEBS || v->count >= USERDATA_BYTES / BLOCK_SIZE_BYTES ||
        number(v->vol, "data_bytes") != v->count * v->leb ||
        !attribute(v->vol, "name", v->name)) return "Invalid userdata volume";
    if (guarded_name(v->name)) {
        if ((!matches(v->vol, "corrupted", "0") && !matches(v->vol, "corrupted", "1")) ||
            (!matches(v->vol, "upd_marker", "0") && !matches(v->vol, "upd_marker", "1")))
            return "Unknown userdata status";
    } else if (!normal_name(v->name) || !healthy(v->vol)) return "Invalid userdata volume";
    struct stat st;
    if (lstat(v->node, &st) || !major(st.st_rdev)) return "Wrong userdata device";
    v->dev = st.st_rdev;
    if (!device_node(v, 0, &st) || lstat(v->ctrl, &st) || !device_node(v, 1, &st))
        return "Wrong userdata device";
    return NULL;
}

static int same_volume(const struct volume *v) {
    struct volume other;
    return !volume_info(&other, v->n) && v->dev == other.dev && v->leb == other.leb &&
           v->count == other.count && !strcmp(v->name, other.name);
}

static int open_ubi(const struct volume *v, int ctrl, int mode) {
    int fd = open(ctrl ? v->ctrl : v->node, mode | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY);
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) || !device_node(v, ctrl, &st))) {
        close(fd);
        return -1;
    }
    return fd;
}

static uint32_t le32(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return le32toh(v);
}

/* UBIFS common header: CRC32 starts after magic and CRC, no final XOR. */
static uint32_t node_crc(const unsigned char *buf, unsigned size) {
    uint32_t crc = UINT32_MAX;
    for (unsigned i = 8; i < size; ++i) {
        crc ^= buf[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    }
    return crc;
}

static int valid_node(const unsigned char *buf, unsigned type, unsigned size) {
    return le32(buf) == 0x06101831 && le32(buf + 16) == size && buf[20] == type &&
           node_crc(buf, size) == le32(buf + 4);
}

static void filesystem_id(const unsigned char *buf, uint32_t id[2]) {
    /* Linux 4.4 ubifs_statfs folds the two halves of the on-media UUID. */
    id[0] = le32(buf + 108) ^ le32(buf + 116);
    id[1] = le32(buf + 112) ^ le32(buf + 120);
}

static int superblock(const unsigned char *buf, unsigned leb, unsigned count, const struct statfs *fs) {
    uint32_t id[2];
    filesystem_id(buf, id);
    unsigned used = le32(buf + 40), version = le32(buf + 80);
    return valid_node(buf, 6, 4096) && le32(buf + 32) == PAGE_BYTES && le32(buf + 36) == leb &&
           used >= MIN_LEBS && used <= count && used <= le32(buf + 44) &&
           version >= 3 && version <= 4 && (!fs || !memcmp(id, &fs->f_fsid, sizeof id));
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

static int mounted(int dir, struct statfs *fs) {
    struct stat st;
    if (fstat(dir, &st) || fstatfs(dir, fs) || fs->f_type != 0x24051905) return -1;
    return mounted_ubi(st.st_dev);
}

static const char *read_volume(struct snapshot *out, int dir) {
    struct statfs fs;
    int n = mounted(dir, &fs);
    if (n < 0) return "Unexpected userdata mount";
    struct volume v;
    const char *err = volume_info(&v, n);
    if (err) return err;
    if (!normal_name(v.name)) return "Userdata restore pending";
    int fd = open_ubi(&v, 0, O_RDONLY);
    if (fd < 0) return "Cannot open userdata";
    if (syncfs(dir)) err = "Cannot sync userdata";
    else err = stream_volume(out, fd, v.leb, v.count, &fs);
    if (!err && !same_volume(&v)) err = "Userdata volume changed";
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

/* The UBI number may change on reboot. Never infer it from the image or
 * assume ubi0; an interrupted volume deliberately has no mount to follow. */
static const char *find_volume(struct volume *v) {
    DIR *dir = opendir(UBI_CLASS);
    if (!dir) return "Userdata not attached";
    int n = -1;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) n = -1;
            break;
        }
        unsigned i;
        char tail, path[48];
        if (sscanf(entry->d_name, "ubi%3u%c", &i, &tail) != 1) continue;
        snprintf(path, sizeof path, UBI_CLASS "/ubi%u", i);
        if (!matches(path, "mtd_num", "7")) continue;
        if (n >= 0) { n = -1; break; }
        n = (int)i;
    }
    if (closedir(dir) || n < 0) return "Userdata not attached";
    return volume_info(v, n);
}

int userdata_interrupted(void) {
    struct volume v;
    if (!offline && !find_volume(&v) && guarded_name(v.name)) offline = 1;
    return offline;
}

static int unmounted(void) {
    struct stat st;
    return mounted_ubi(0) == NO_MOUNT && !lstat(STATE_DIR, &st) && S_ISDIR(st.st_mode);
}

/* Match the Linux 4.4 superblock fields from key format through read-only
 * compatibility, including the full UUID, not just statfs's 64-bit fold.
 * An interrupted update may no longer have a readable superblock; its
 * exact approved image is pinned in the UBI volume table instead. */
static const char *check_live(const struct volume *v, const unsigned char *sb, int sync_data) {
    int dir = open(STATE_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0) return "Userdata not mounted";
    struct statfs fs;
    const char *err = NULL;
    if (mounted(dir, &fs) != v->n || install_state() != NO_REQUEST)
        err = "Userdata not idle";
    else if (sync_data && syncfs(dir)) err = "Cannot sync userdata";
    else {
        unsigned char live[4096];
        int fd = open_ubi(v, 0, O_RDONLY);
        if (fd < 0) err = "Cannot open userdata";
        else {
            if (read(fd, live, sizeof live) != sizeof live || !superblock(live, v->leb, v->count, &fs) ||
                memcmp(live + 24, sb + 24, 128 - 24)) err = "Wrong userdata filesystem";
            if (close(fd) && !err) err = "Cannot close userdata";
        }
    }
    if (close(dir) && !err) err = "Cannot close userdata";
    return err;
}

/* Linux 4.4 appends one master per min-I/O unit in LEBs 1 and 2.
 * Validate the complete runs, not just their (potentially stale) first
 * nodes. The current copies must agree apart from their common headers. */
static const char *check_masters(const struct image *img, unsigned leb, unsigned char *buf) {
    unsigned used = le32(buf + 40), log = le32(buf + 56), lpt = le32(buf + 60), orph = le32(buf + 64);
    if (log < 2 || lpt < 2 || !orph || log >= used || lpt >= used || orph >= used ||
        3 + log + lpt + orph >= used) return "Invalid UBIFS layout";
    unsigned char master[512];
    unsigned block = 0, last = 0;
    for (unsigned copy = 1; copy <= 2; ++copy) {
        unsigned end = 0;
        for (unsigned off = 0; off < leb; off += PAGE_BYTES) {
            unsigned pos = copy * leb + off;
            if (pos / BLOCK_SIZE_BYTES != block) {
                block = pos / BLOCK_SIZE_BYTES;
                const char *err = image_read_block(img, block, buf);
                if (err) return err;
            }
            const unsigned char *p = buf + pos % BLOCK_SIZE_BYTES;
            if (le32(p) == UINT32_MAX) continue;
            if (off != end || !valid_node(p, 7, sizeof master)) return "Invalid UBIFS master";
            end = off + PAGE_BYTES;
            if (copy == 1) memcpy(master, p, sizeof master);
            else if (end == last && memcmp(master + 24, p + 24, sizeof master - 24))
                return "Mismatched UBIFS masters";
        }
        if (!end || (copy == 2 && end != last)) return "Incomplete UBIFS masters";
        last = end;
    }
    unsigned root = le32(master + 48), off = le32(master + 52), len = le32(master + 56);
    if (le32(master + 164) != used || le32(master + 44) < 3 || le32(master + 44) >= 3 + log ||
        root < 3 + log + lpt + orph || root >= used || off >= leb || off % 8 ||
        len < 48 || len > leb - off) return "Invalid UBIFS master layout";
    return NULL;
}

static const char *prepare_volume(const struct image *img, struct volume *v, uint32_t id[2],
                                  unsigned char *buf) {
    const char *err = find_volume(v);
    if (err) return err;
    if (img->file_size != img->size || img->size != v->leb * v->count) return "Wrong userdata size";
    err = image_read_block(img, 0, buf);
    if (err) return err;
    if (!superblock(buf, v->leb, v->count, NULL)) return "Invalid userdata header";
    filesystem_id(buf, id);
    if (guarded_name(v->name)) {
        char hex[65];
        sha_text(img->sha, hex);
        if (memcmp(v->name + 5, hex, 64)) return "Not the interrupted backup";
        if (!unmounted()) return "Userdata still mounted";
    } else {
        if (offline) return "Userdata unavailable";
        err = check_live(v, buf, 0);
        if (err) return err;
    }
    return check_masters(img, v->leb, buf);
}

const char *userdata_check(const struct image *img) {
    struct volume v;
    uint32_t id[2];
    unsigned char *buf = malloc(BLOCK_SIZE_BYTES);
    if (!buf) return "Out of memory";
    const char *err = prepare_volume(img, &v, id, buf);
    free(buf);
    return err;
}

static const char *rename_volume(struct volume *v, const char *name) {
    struct ubi_rnvol_req req = {.count = 1};
    req.ents[0].name_len = strlen(name);
    strcpy(req.ents[0].name, name);
    int fd = open_ubi(v, 1, O_RDWR);
    if (fd < 0) return "Cannot open UBI control";
    int ok = unmounted() && same_volume(v) && !ioctl(fd, UBI_IOCRNVOL, &req);
    if (close(fd) || !ok) return "Cannot rename userdata";
    strcpy(v->name, req.ents[0].name);
    return same_volume(v) ? NULL : "Cannot verify userdata name";
}

static const char *update_volume(const struct volume *v, const struct image *img, unsigned char *buf) {
    int fd = open_ubi(v, 0, O_RDWR);
    if (fd < 0) return "Cannot open userdata writer";
    __s64 bytes = img->size;
    const char *err = check_power();
    if (!err && (!unmounted() || !same_volume(v) || !guarded_name(v->name)))
        err = "Userdata volume changed";
    if (!err && ioctl(fd, UBI_IOCVOLUP, &bytes)) err = "Cannot start UBI update";
    for (unsigned i = 0; !err && bytes; ++i) {
        size_t n = bytes > BLOCK_SIZE_BYTES ? BLOCK_SIZE_BYTES : (size_t)bytes;
        err = image_read_block(img, i, buf);
        if (!err && write(fd, buf, n) != (ssize_t)n) err = "Cannot write userdata";
        bytes -= n;
    }
    if (close(fd) && !err) err = "Cannot close userdata";
    if (err) return err;
    if (!same_volume(v) || !healthy(v->vol)) return "Incomplete UBI update";

    fd = open_ubi(v, 0, O_RDONLY);
    if (fd < 0) return "Cannot reopen userdata";
    hash_ctx *hash = hash_begin();
    unsigned char sha[SHA_LEN];
    if (!hash) err = "Cannot start readback";
    for (unsigned i = 0; !err && i < v->count; ++i)
        if (read(fd, buf, v->leb) != (ssize_t)v->leb || hash_update(hash, buf, v->leb))
            err = "Cannot read back userdata";
    if (!err && read(fd, buf, 1) != 0) err = "Unexpected userdata size";
    if (close(fd) && !err) err = "Cannot close userdata";
    if (hash_end(hash, err ? NULL : sha) && !err) err = "Cannot hash userdata";
    if (!err && memcmp(img->sha, sha, SHA_LEN)) err = "Userdata SHA mismatch";
    return err;
}

static int missing(int dir, const char *name) {
    struct stat st;
    return fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) && errno == ENOENT;
}

/* Only after exact readback, while the durable guard still suppresses
 * startup mounting, discard any restored automatic or torn instructions.
 * Never follow links, or remove records from the original live volume. */
static const char *mount_volume(const struct volume *v, const uint32_t id[2], int scrub) {
    if (!unmounted() || !same_volume(v) || !healthy(v->vol) ||
        mount(v->node, STATE_DIR, "ubifs", MS_SYNCHRONOUS, NULL)) return "Cannot mount userdata";
    int dir = open(STATE_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    struct statfs fs;
    const char *err = NULL;
    if (dir < 0 || mounted(dir, &fs) != v->n || memcmp(id, &fs.f_fsid, sizeof fs.f_fsid))
        err = "Wrong userdata mount";
    else if (scrub && ((unlinkat(dir, ".disc-install", 0) && errno != ENOENT) ||
                      (unlinkat(dir, ".disc-source", 0) && errno != ENOENT) || syncfs(dir)))
        err = "Cannot clear restored request";
    else if (!missing(dir, ".disc-install") || !missing(dir, ".disc-source") ||
             install_state() != NO_REQUEST || !same_volume(v) || !healthy(v->vol))
        err = "Unsafe restored userdata";
    if (dir >= 0 && close(dir) && !err) err = "Cannot close userdata";
    if ((err || scrub) && umount(STATE_DIR)) err = "Cannot unmount userdata";
    return err;
}

const char *userdata_restore(const struct image *img) {
    struct volume v;
    uint32_t id[2];
    unsigned char *buf = malloc(BLOCK_SIZE_BYTES);
    if (!buf) return "Out of memory";
    const char *err = prepare_volume(img, &v, id, buf);
    if (!err) err = check_power();
    if (!err) err = guard_userdata_boot(guarded_name(v.name) != NULL);
    if (!err && normal_name(v.name)) {
        char hex[65], guard[VALUE_SIZE];
        sha_text(img->sha, hex);
        snprintf(guard, sizeof guard, "sdcr-%s-%.9s", hex, v.name);
        err = image_read_block(img, 0, buf);
        if (!err) err = check_live(&v, buf, 1);
        if (!err && !same_volume(&v)) err = "Userdata volume changed";
        if (!err && umount(STATE_DIR)) err = "Cannot unmount userdata";
        if (!err) {
            offline = 1;
            err = rename_volume(&v, guard);
            if (err && normal_name(v.name) && !mount_volume(&v, id, 0)) offline = 0;
        }
    }
    if (!err) {
        offline = 1;
        err = update_volume(&v, img, buf);
    }
    free(buf);
    if (!err) err = mount_volume(&v, id, 1);
    /* Release the guard only after a clean unmount commits the cleanup.
     * UBI may require exclusive access for the metadata rename. */
    if (!err) err = check_power();
    if (!err) {
        char guard[VALUE_SIZE];
        strcpy(guard, v.name);
        err = rename_volume(&v, guarded_name(guard));
        if (!err) {
            err = mount_volume(&v, id, 0);
            if (!err) offline = 0;
            else if (!check_power() && rename_volume(&v, guard)) err = "Cannot guard userdata";
        }
    }
    return err;
}
