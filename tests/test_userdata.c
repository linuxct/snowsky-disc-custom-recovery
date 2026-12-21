/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Synthetic mount namespace, sysfs and UBI volume. No device access. */
#define _GNU_SOURCE
#include <assert.h>
#include <endian.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "snapshot.h"

#define MOUNT "34 15 0:27 / /usr/data rw,noatime shared:6 - ubifs /dev/ubi3_0 rw,sync\n"
#define UBI "/sys/class/ubi/ubi3"
#define VOL UBI "_0/"
#define MTD "/sys/class/mtd/mtd7/"
#define NODE "/dev/ubi3_0"
#define LEB 126976u
#define COUNT 20u
static unsigned char image[COUNT][LEB];
static const char *replace_path, *replace_value;
static enum fault {
    NONE, WRONG_FS, WRONG_MOUNT, SYMLINK, REGULAR, SWAPPED, OTHER_MINOR, SYNC,
    UUID, IO_ERROR, SHORT_READ, EXTRA, LATE_DAMAGE, APPEND, CLOSE
} fault;
static int dir_open, node_open, synced;
static size_t pos;
enum { DIR_FD = 100000, NODE_FD };

static FILE *test_fopen(const char *path, const char *mode) {
    static const struct { const char *path, *value; } files[] = {
        {"/proc/self/mountinfo", "15 1 0:4 / / rw - squashfs rootfs ro\n" MOUNT},
        {UBI "/mtd_num", "7\n"}, {UBI "/min_io_size", "2048\n"},
        {MTD "name", "userdata\n"}, {MTD "offset", "181403648\n"},
        {MTD "size", "87031808\n"}, {MTD "erasesize", "131072\n"}, {MTD "writesize", "2048\n"},
        {VOL "type", "dynamic\n"}, {VOL "usable_eb_size", "126976\n"},
        {VOL "reserved_ebs", "20\n"}, {VOL "data_bytes", "2539520\n"},
        {VOL "dev", "249:1\n"}, {VOL "corrupted", "0\n"}, {VOL "upd_marker", "0\n"}
    };
    assert(!strcmp(mode, "re"));
    for (unsigned i = 0; i < sizeof files / sizeof *files; ++i) {
        if (strcmp(path, files[i].path)) continue;
        const char *s = files[i].value;
        if (replace_path && !strcmp(path, replace_path)) s = replace_value;
        if (fault == LATE_DAMAGE && pos && !strcmp(path, VOL "corrupted")) s = "1\n";
        return s ? fmemopen((void *)s, strlen(s), "r") : NULL;
    }
    abort();
}

static int test_open(const char *path, int flags) {
    assert((flags & O_ACCMODE) == O_RDONLY && (flags & O_NOFOLLOW) && !(flags & (O_TRUNC | O_CREAT)));
    if (!strcmp(path, "/usr/data")) {
        assert(!dir_open && (flags & O_DIRECTORY));
        dir_open = 1;
        return DIR_FD;
    }
    assert(!strcmp(path, NODE) && dir_open && !node_open && fault != SYMLINK && fault != REGULAR);
    node_open = 1;
    return NODE_FD;
}

static int test_lstat(const char *path, struct stat *st) {
    assert(!strcmp(path, NODE));
    *st = (struct stat){.st_mode = fault == SYMLINK ? S_IFLNK : fault == REGULAR ? S_IFREG : S_IFCHR,
                        .st_rdev = makedev(249, 1)};
    return 0;
}

static int test_fstat(int fd, struct stat *st) {
    assert(dir_open);
    if (fd == DIR_FD) {
        *st = (struct stat){.st_mode = S_IFDIR, .st_dev = makedev(0, fault == WRONG_MOUNT ? 28 : 27)};
    } else {
        assert(fd == NODE_FD && node_open);
        *st = (struct stat){.st_mode = S_IFCHR,
                            .st_rdev = makedev(fault == SWAPPED ? 248 : 249, fault == OTHER_MINOR ? 2 : 1)};
    }
    return 0;
}

static int test_fstatfs(int fd, struct statfs *fs) {
    assert(fd == DIR_FD && dir_open);
    *fs = (struct statfs){.f_type = fault == WRONG_FS ? 0x73717368 : 0x24051905};
    uint32_t id[] = {0x11223344 ^ 0x12345678, 0x99887766 ^ 0x87654321};
    if (fault == UUID) id[1] ^= 1;
    memcpy(&fs->f_fsid, id, sizeof id);
    return 0;
}

static int test_syncfs(int fd) {
    assert(fd == DIR_FD && dir_open && !synced && !pos);
    if (fault == SYNC) return -1;
    synced = 1;
    return 0;
}

static ssize_t test_read(int fd, void *buf, size_t n) {
    assert(fd == NODE_FD && dir_open && node_open && synced);
    if (pos == sizeof image) return fault == EXTRA ? 1 : 0;
    assert(n <= sizeof image - pos);
    if (pos + n == sizeof image) {
        if (fault == SHORT_READ) --n;
        else if (fault == IO_ERROR) return -1;
    }
    memcpy(buf, (unsigned char *)image + pos, n);
    pos += n;
    return n;
}

static int test_close(int fd) {
    if (fd == NODE_FD) {
        assert(node_open);
        node_open = 0;
        return fault == CLOSE ? -1 : 0;
    }
    assert(fd == DIR_FD && dir_open);
    dir_open = 0;
    return 0;
}

#define fopen test_fopen
#define open test_open
#define lstat test_lstat
#define fstat test_fstat
#define fstatfs test_fstatfs
#define syncfs test_syncfs
#define read test_read
#define close test_close
#include "../recovery/userdata.c"
#undef fopen
#undef open
#undef lstat
#undef fstat
#undef fstatfs
#undef syncfs
#undef read
#undef close

struct snapshot { size_t size; };
static struct snapshot output;
const char *snapshot_append(struct snapshot *out, const void *buf, size_t size) {
    assert(out == &output && size && size <= sizeof image - out->size);
    assert(!memcmp(buf, (unsigned char *)image + out->size, size));
    if (fault == APPEND) return "SD full";
    out->size += size;
    return NULL;
}

static const char *attempt(enum fault f) {
    fault = f;
    pos = output.size = synced = 0;
    const char *err = read_userdata(&output);
    assert(!dir_open && !node_open);
    return err;
}

static void reject(const char *path, const char *value) {
    replace_path = path;
    replace_value = value;
    assert(attempt(NONE) && !pos && !output.size);
    replace_path = NULL;
}

static void field(unsigned i, unsigned off, uint32_t value) {
    value = htole32(value);
    memcpy(image[i] + off, &value, sizeof value);
}

static void fixture(void) {
    /* CRC fixtures are ~zlib.crc32(node[8:length]), independent of the reader. */
    for (unsigned i = 0; i < 3; ++i) {
        field(i, 0, 0x06101831);
        field(i, 8, i + 1);
        field(i, 16, i ? 512 : 4096);
        image[i][20] = i ? 7 : 6;
    }
    field(0, 4, 0xcd30c7c3);
    field(0, 32, 2048);
    field(0, 36, LEB);
    field(0, 40, 18); /* The filesystem is smaller than the UBI volume. */
    field(0, 44, 18);
    field(0, 80, 4);
    field(0, 108, 0x11223344);
    field(0, 112, 0x99887766);
    field(0, 116, 0x12345678);
    field(0, 120, 0x87654321);
    field(1, 4, 0x59ad556b);
    field(2, 4, 0x559da076);
    for (unsigned i = 3; i < COUNT; ++i) memset(image[i], i, LEB);
    memset(image[18], 0xff, LEB);
}

int main(void) {
    fixture();
    assert(!attempt(NONE) && output.size == sizeof image);
    reject("/proc/self/mountinfo", MOUNT MOUNT);
    reject("/proc/self/mountinfo", "34 15 0:27 / /usr/data rw - ubifs /dev/ubi3_1 rw,sync\n");
    reject("/proc/self/mountinfo", "34 15 0:27 / /usr/data rw - ubifs /dev/ubi3_0/other rw,sync\n");
    reject("/proc/self/mountinfo", "34 15 0:27 / /usr/data rw - ubifs /dev/ubi3_0 rw\n");
    reject("/proc/self/mountinfo", "34 15 0:27 / /usr/data rw - ext4 /dev/ubi3_0 rw,sync\n");
    reject(UBI "/mtd_num", "4\n");
    reject(MTD "name", "rootfs2\n");
    reject(MTD "size", "83886080\n");
    reject(VOL "dev", "248:1\n");
    reject(VOL "type", "static\n");
    reject(VOL "data_bytes", "2539520x\n");
    reject(VOL "data_bytes", "2539519\n");
    reject(VOL "reserved_ebs", "999999999\n");
    reject(VOL "usable_eb_size", "0\n");
    reject(VOL "corrupted", "1\n");
    reject(VOL "upd_marker", "1\n");
    reject(VOL "upd_marker", NULL);
    for (enum fault f = WRONG_FS; f <= CLOSE; ++f) {
        const char *err = attempt(f);
        assert(err);
        if (f <= SYNC) assert(!pos);
        if (f == UUID) assert(!output.size);
        if (f == APPEND) assert(!strcmp(err, "SD full") && pos < sizeof image);
    }
    image[2][511] ^= 1;
    assert(attempt(NONE));
    image[2][511] ^= 1;
    image[0][0] ^= 1;
    assert(attempt(NONE) && !output.size);
    image[0][0] ^= 1;
    field(0, 36, 129024);
    field(0, 4, 0x6f049c6f);
    assert(attempt(NONE) && !output.size);
    field(0, 36, LEB);
    field(0, 40, 22);
    field(0, 44, 22);
    field(0, 4, 0x06065446);
    assert(attempt(NONE) && !output.size);
    puts("Logical userdata volume and source guards passed");
    return 0;
}
