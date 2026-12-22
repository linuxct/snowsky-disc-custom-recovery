/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Synthetic mount namespace, sysfs and UBI volume. No device access. */
#define _GNU_SOURCE
#include <assert.h>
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
#include "snapshot.h"

#define MOUNT "34 15 0:27 / /usr/data rw,noatime shared:6 - ubifs /dev/ubi3_0 rw,sync\n"
#define UBI "/sys/class/ubi/ubi3"
#define VOL UBI "_0/"
#define MTD "/sys/class/mtd/mtd7/"
#define UBI_CTRL_NODE "/dev/ubi3"
#define NODE UBI_CTRL_NODE "_0"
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
enum { DIR_FD = 100000, NODE_FD, CTRL_FD };
static int restoring, is_mounted = 1, ctrl_open, writing, update, bad, gate, powers;
static int renames, updates, mounts, stale, removes, readback, original_fd;
static char label[132] = "user_data\n";
static enum install_state request;
static enum restore_fault {
    OK, BAD_CONTROL, NO_POWER, BOOT_FAILED, LATE_REQUEST, BUSY, RENAME_FAILED,
    WRITER_RO, WRONG_WRITER, NO_UPDATE, SD_CHANGED, SHORT_WRITE, STUCK_MARKER,
    VERIFY_DAMAGE, VERIFY_SHORT, MOUNT_FAILED, REMOVE_FAILED, SYNC_FAILED,
    UNSAFE, RELEASE_FAILED, FINAL_MOUNT_FAILED
} inject;

static int guarded(void) {
    return !strncmp(label, "sdcr-", 5);
}

static struct dirent entry = {.d_name = "ubi3"};
static int listed;

static DIR *test_opendir(const char *path) {
    assert(!strcmp(path, "/sys/class/ubi"));
    listed = 0;
    return (DIR *)&entry;
}

static struct dirent *test_readdir(DIR *dir) {
    assert(dir == (DIR *)&entry);
    return listed++ ? NULL : &entry;
}

static int test_closedir(DIR *dir) {
    assert(dir == (DIR *)&entry);
    return 0;
}

static FILE *test_fopen(const char *path, const char *mode) {
    static const struct { const char *path, *value; } files[] = {
        {"/proc/self/mountinfo", "15 1 0:4 / / rw - squashfs rootfs ro\n" MOUNT},
        {UBI "/mtd_num", "7\n"}, {UBI "/min_io_size", "2048\n"},
        {UBI "/dev", "249:0\n"}, {UBI "/volumes_count", "1\n"}, {UBI "/ro_mode", "0\n"},
        {UBI "/eraseblock_size", "126976\n"}, {VOL "alignment", "1\n"}, {VOL "name", label},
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
        if (!is_mounted && !strcmp(path, "/proc/self/mountinfo")) s = "15 1 0:4 / / rw - squashfs rootfs ro\n";
        if (update && !strcmp(path, VOL "upd_marker")) s = "1\n";
        if (bad && !strcmp(path, VOL "corrupted")) s = "1\n";
        if (replace_path && !strcmp(path, replace_path)) s = replace_value;
        if (fault == LATE_DAMAGE && pos && !strcmp(path, VOL "corrupted")) s = "1\n";
        return s ? fmemopen((void *)s, strlen(s), "r") : NULL;
    }
    abort();
}

static int test_open(const char *path, int flags) {
    assert((flags & O_NOFOLLOW) && !(flags & (O_TRUNC | O_CREAT)));
    if (!strcmp(path, "/usr/data")) {
        assert(is_mounted && !dir_open && (flags & O_DIRECTORY) && (flags & O_ACCMODE) == O_RDONLY);
        dir_open = 1;
        return DIR_FD;
    }
    if (!strcmp(path, UBI_CTRL_NODE)) {
        assert(restoring && gate && !is_mounted && !ctrl_open && !node_open && (flags & O_ACCMODE) == O_RDWR);
        ctrl_open = 1;
        return CTRL_FD;
    }
    assert(!strcmp(path, NODE) && !node_open && fault != SYMLINK && fault != REGULAR);
    writing = (flags & O_ACCMODE) == O_RDWR;
    if (writing) {
        assert(restoring && gate && !is_mounted && !dir_open && guarded());
        if (inject == WRITER_RO) return -1;
    } else {
        assert((flags & O_ACCMODE) == O_RDONLY);
        assert((is_mounted && dir_open) || (restoring && guarded() && updates && !update && !bad));
    }
    node_open = 1;
    pos = 0;
    return NODE_FD;
}

static int test_lstat(const char *path, struct stat *st) {
    if (!strcmp(path, UBI_CTRL_NODE)) {
        *st = (struct stat){.st_mode = S_IFCHR, .st_rdev = makedev(249, 0)};
        return 0;
    }
    if (!strcmp(path, "/usr/data")) {
        *st = (struct stat){.st_mode = S_IFDIR};
        return 0;
    }
    assert(!strcmp(path, NODE));
    *st = (struct stat){.st_mode = fault == SYMLINK ? S_IFLNK : fault == REGULAR ? S_IFREG : S_IFCHR,
                        .st_rdev = makedev(249, 1)};
    return 0;
}

static int test_fstat(int fd, struct stat *st) {
    if (fd == CTRL_FD) {
        assert(ctrl_open);
        *st = (struct stat){.st_mode = S_IFCHR, .st_rdev = makedev(inject == BAD_CONTROL ? 250 : 249, 0)};
    } else if (fd == DIR_FD) {
        assert(dir_open);
        *st = (struct stat){.st_mode = S_IFDIR, .st_dev = makedev(0, fault == WRONG_MOUNT ? 28 : 27)};
    } else {
        assert(fd == NODE_FD && node_open);
        *st = (struct stat){.st_mode = S_IFCHR,
                            .st_rdev = makedev(fault == SWAPPED || (writing && inject == WRONG_WRITER) ? 248 : 249,
                                               fault == OTHER_MINOR ? 2 : 1)};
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
    if (restoring) {
        assert(fd == DIR_FD && dir_open && is_mounted);
        if (!guarded()) return 0;
        assert(!stale && (request == NO_REQUEST || inject == UNSAFE));
        if (inject == SYNC_FAILED) return -1;
        synced = 1;
        return 0;
    }
    assert(fd == DIR_FD && dir_open && !synced && !pos);
    if (fault == SYNC) return -1;
    synced = 1;
    return 0;
}

static ssize_t test_read(int fd, void *buf, size_t n) {
    assert(fd == NODE_FD && node_open && !writing);
    if (!restoring) assert(dir_open && synced);
    if (pos == sizeof image) {
        if (restoring) readback = 1;
        return fault == EXTRA ? 1 : 0;
    }
    assert(n <= sizeof image - pos);
    if (pos + n == sizeof image) {
        if (fault == SHORT_READ || inject == VERIFY_SHORT) --n;
        else if (fault == IO_ERROR) return -1;
    }
    memcpy(buf, (unsigned char *)image + pos, n);
    if (inject == VERIFY_DAMAGE && pos + n == sizeof image) ((unsigned char *)buf)[n - 1] ^= 1;
    pos += n;
    return n;
}

static int test_close(int fd) {
    if (fd == CTRL_FD) {
        assert(ctrl_open);
        ctrl_open = 0;
        return 0;
    }
    if (fd == NODE_FD) {
        assert(node_open);
        node_open = 0;
        return fault == CLOSE ? -1 : 0;
    }
    assert(fd == DIR_FD && dir_open);
    dir_open = 0;
    return 0;
}

const char *check_power(void) {
    ++powers;
    return inject == NO_POWER ? "Low battery" : NULL;
}

const char *guard_userdata_boot(int resuming) {
    assert(resuming == guarded());
    assert(powers && (guarded() || (is_mounted && request == NO_REQUEST)));
    ++gate;
    if (inject == LATE_REQUEST) request = READY;
    return inject == BOOT_FAILED ? "Boot selection failed" : NULL;
}

enum install_state install_state(void) {
    assert(is_mounted);
    return request;
}

static int test_umount(const char *path) {
    assert(!strcmp(path, "/usr/data") && is_mounted && !node_open && !dir_open && !ctrl_open && gate);
    if (!guarded()) assert(request == NO_REQUEST);
    if (inject == BUSY) return -1;
    is_mounted = 0;
    return 0;
}

static int test_mount(const char *path, const char *target, const char *type, unsigned long flags,
                      const void *data) {
    assert(!strcmp(path, NODE) && !strcmp(target, "/usr/data") && !strcmp(type, "ubifs"));
    assert(flags == MS_SYNCHRONOUS && !data && !is_mounted && !update && !bad);
    ++mounts;
    if (guarded()) {
        assert(readback);
        if (inject == MOUNT_FAILED) return -1;
        request = inject == REMOVE_FAILED ? READY : INVALID_REQUEST;
        stale = 1;
    } else {
        assert(request == NO_REQUEST && !stale);
        if (inject == FINAL_MOUNT_FAILED) return -1;
    }
    is_mounted = 1;
    return 0;
}

static int test_unlinkat(int dir, const char *name, int flags) {
    assert(dir == DIR_FD && dir_open && is_mounted && readback && guarded() && !flags);
    ++removes;
    if (!strcmp(name, ".disc-install")) {
        if (inject == REMOVE_FAILED) { errno = EIO; return -1; }
        if (inject != UNSAFE) request = NO_REQUEST;
    } else {
        assert(!strcmp(name, ".disc-source"));
        stale = 0;
    }
    return 0;
}

static int test_fstatat(int dir, const char *name, struct stat *st, int flags) {
    (void)st;
    assert(dir == DIR_FD && dir_open && is_mounted && flags == AT_SYMLINK_NOFOLLOW);
    if (!strcmp(name, ".disc-install")) {
        if (request != NO_REQUEST) return 0;
    } else {
        assert(!strcmp(name, ".disc-source"));
        if (stale) return 0;
    }
    errno = ENOENT;
    return -1;
}

static int test_ioctl(int fd, unsigned long op, void *arg) {
    assert(!is_mounted && !dir_open && gate && powers);
    if (op == UBI_IOCRNVOL) {
        struct ubi_rnvol_req *req = arg;
        const char *name = req->ents[0].name;
        assert(fd == CTRL_FD && ctrl_open && !node_open && req->count == 1 && !req->ents[0].vol_id);
        assert((size_t)req->ents[0].name_len == strlen(name));
        if (guarded()) {
            assert(!strcmp(name, "user_data") && readback && synced && !stale && request == NO_REQUEST);
            if (inject == RELEASE_FAILED) return -1;
        } else {
            assert(!strncmp(name, "sdcr-", 5) && strlen(name) == 79 && !strcmp(name + 69, "-user_data"));
            if (inject == RENAME_FAILED) return -1;
        }
        ++renames;
        snprintf(label, sizeof label, "%s\n", name);
        return 0;
    }
    assert(op == UBI_IOCVOLUP && fd == NODE_FD && writing && node_open && guarded());
    assert(*(__s64 *)arg == sizeof image && powers >= 2 && !pos);
    if (inject == NO_UPDATE) return -1;
    ++updates;
    update = bad = 1;
    memset(image, 0xff, sizeof image);
    if (inject == SD_CHANGED) assert(pwrite(original_fd, "X", 1, 4 * BLOCK_SIZE_BYTES) == 1);
    return 0;
}

static ssize_t test_write(int fd, const void *buf, size_t n) {
    assert(fd == NODE_FD && node_open && writing && update && !is_mounted && guarded());
    assert(n <= BLOCK_SIZE_BYTES && n <= sizeof image - pos);
    if (inject == SHORT_WRITE && pos) --n;
    memcpy((unsigned char *)image + pos, buf, n);
    pos += n;
    if (pos == sizeof image && inject != STUCK_MARKER) update = bad = 0;
    return n;
}

#define opendir test_opendir
#define readdir test_readdir
#define closedir test_closedir
#define write test_write
#define ioctl test_ioctl
#define mount test_mount
#define umount test_umount
#define unlinkat test_unlinkat
#define fstatat test_fstatat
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
#undef opendir
#undef readdir
#undef closedir
#undef write
#undef ioctl
#undef mount
#undef umount
#undef unlinkat
#undef fstatat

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

static void restore_fixture(void) {
    memset(image, 0, sizeof image);
    fixture();
    field(0, 56, 2);
    field(0, 60, 2);
    field(0, 64, 1);
    field(0, 4, node_crc(image[0], 4096));
    for (unsigned i = 1; i <= 2; ++i) {
        memset(image[i] + PAGE_BYTES, 0xff, LEB - PAGE_BYTES);
        field(i, 44, 3);
        field(i, 48, 9);
        field(i, 56, 48);
        field(i, 164, 18);
        field(i, 4, node_crc(image[i], 512));
        /* The current masters lie in different image blocks. */
        for (unsigned j = 1; j <= 4; ++j) memcpy(image[i] + j * PAGE_BYTES, image[i], 512);
    }
    strcpy(label, "user_data\n");
    is_mounted = restoring = 1;
    fault = NONE;
    inject = OK;
    request = NO_REQUEST;
    renames = updates = mounts = stale = removes = readback = 0;
    synced = offline = update = bad = gate = powers = 0;
}

static void capture(struct image *img) {
    char path[] = ".test-userdata-XXXXXX";
    original_fd = mkstemp(path);
    assert(original_fd >= 0 && write(original_fd, image, sizeof image) == sizeof image);
    assert(!image_open(img, path, sizeof image));
    assert(!unlink(path));
}

static void release(const struct image *img) {
    assert(!close(img->fd) && !close(original_fd));
    assert(!dir_open && !ctrl_open && !node_open);
}

static void reject_backup(void) {
    struct image img;
    capture(&img);
    restore_fixture();
    assert(userdata_check(&img) && userdata_restore(&img));
    assert(!gate && !updates && !renames && is_mounted);
    release(&img);
}

static void test_restore(void) {
    restore_fixture();
    image[2][4 * PAGE_BYTES + 511] ^= 1;
    reject_backup();
    field(1, 4 * PAGE_BYTES + 48, 10);
    field(1, 4 * PAGE_BYTES + 4, node_crc(image[1] + 4 * PAGE_BYTES, 512));
    reject_backup();
    field(0, 36, 129024);
    field(0, 4, node_crc(image[0], 4096));
    reject_backup();
    field(0, 72, 0xffffffff); /* Incompatible index fanout despite matching UUID. */
    field(0, 4, node_crc(image[0], 4096));
    reject_backup();
    /* A different filesystem can have the same statfs ID. */
    field(0, 108, 0x11223345);
    field(0, 116, 0x12345679);
    field(0, 4, node_crc(image[0], 4096));
    reject_backup();
    struct image img;
    capture(&img);
    assert(!userdata_check(&img) && !gate && !updates && !renames && is_mounted);
    --img.size;
    assert(userdata_restore(&img) && !gate);
    ++img.size;
    for (request = READY; request <= CHECKING; ++request)
        assert(userdata_restore(&img) && !gate && !updates && !renames && is_mounted);
    for (enum restore_fault f = BAD_CONTROL; f <= FINAL_MOUNT_FAILED; ++f) {
        restore_fixture();
        inject = f;
        assert(userdata_restore(&img));
        assert(!dir_open && !ctrl_open && !node_open);
        if (f <= RENAME_FAILED) {
            assert(is_mounted && !userdata_interrupted() && !updates && !renames);
            continue;
        }
        assert(!is_mounted && guarded() && userdata_interrupted());
        if (f <= NO_UPDATE) assert(!updates);
        if (f == SD_CHANGED) {
            assert(pos == 4 * BLOCK_SIZE_BYTES);
            assert(pwrite(original_fd, "\004", 1, 4 * BLOCK_SIZE_BYTES) == 1);
        }
        if (f == SHORT_WRITE || f == SD_CHANGED || f == STUCK_MARKER) assert(update && bad);
        if (f <= VERIFY_SHORT) assert(!mounts && !removes);
        if (f == REMOVE_FAILED) assert(request == READY && stale);
        /* Process state is gone on reboot. Detect clean as well as torn
         * guarded volumes, and never accept a different replacement SD. */
        offline = 0;
        assert(userdata_interrupted());
        int before = updates;
        inject = OK;
        gate = 0;
        img.sha[0] ^= 1;
        assert(userdata_check(&img) && userdata_restore(&img));
        assert(!gate && updates == before && !is_mounted);
        img.sha[0] ^= 1;
        if (f != SHORT_WRITE) continue;
        replace_path = VOL "type";
        replace_value = "static\n";
        assert(userdata_interrupted() && userdata_restore(&img) && !gate);
        replace_path = VOL "dev";
        replace_value = "250:1\n";
        assert(userdata_interrupted() && userdata_restore(&img) && !gate);
        replace_path = VOL "reserved_ebs";
        replace_value = "21\n";
        assert(userdata_interrupted() && userdata_restore(&img) && !gate);
        replace_path = NULL;
        assert(!userdata_check(&img) && !userdata_restore(&img));
        assert(updates == 2 && renames == 2 && !userdata_interrupted() && is_mounted);
    }
    restore_fixture();
    image[14][LEB - 1] ^= 1;
    assert(!userdata_restore(&img));
    unsigned char sha[SHA_LEN];
    assert(!hash_block(image, sizeof image, sha) && !memcmp(sha, img.sha, SHA_LEN));
    assert(readback && synced && is_mounted && !guarded() && !userdata_interrupted());
    assert(!stale && request == NO_REQUEST && removes == 2 && mounts == 2 && updates == 1 && renames == 2);
    release(&img);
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
    reject(UBI "/volumes_count", "2\n");
    reject(UBI "/dev", "249:1\n");
    reject(UBI "/ro_mode", "1\n");
    reject(VOL "name", "rootfs\n");
    reject(VOL "name", "sdcr-invalid-user_data\n");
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
    test_restore();
    puts("Logical userdata backup, guarded restore and interruption tests passed");
    return 0;
}
