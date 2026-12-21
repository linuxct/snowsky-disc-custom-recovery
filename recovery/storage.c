/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Same device lock, CW221X bus and GPIO fallback as the pinned engine. */
#include "device.c"
#include <errno.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include "storage.h"

#define LOG_FILE CARD "/disc-recovery.log"
static int mounted;
static int console = -1;

int card_mounted(void) { return mounted; }

static const char *card_device(void) {
    const char *const devices[] = {"/dev/mmcblk0p1", "/dev/sda1"};
    struct stat st;
    for (unsigned i = 0; i < sizeof devices / sizeof *devices; ++i)
        if (!lstat(devices[i], &st) && S_ISBLK(st.st_mode)) return devices[i];
    return NULL;
}

static int battery(void) {
    FILE *f = fopen("/sys/class/power_supply/cw221X-bat/capacity", "re");
    int soc = -1;
    if (f) {
        char extra;
        if (fscanf(f, "%3d %c", &soc, &extra) != 1) soc = -1;
        fclose(f);
    } else {
        struct power_bus bus;
        if (!open_power_bus(&bus)) {
            if (power_reg(&bus, GAUGE, 0) == 0xa0 && power_reg(&bus, GAUGE, 8) == 0) {
                int state = power_reg(&bus, GAUGE, 0xa7);
                if (state >= 0 && (state & 12) == 12) soc = power_reg(&bus, GAUGE, 4);
            }
            if (bus.fd >= 0) close(bus.fd);
            else power_pins_close(&bus.pins);
        }
    }
    return soc >= 0 && soc <= 100 ? soc : -1;
}

void status_line(char text[64]) {
    int soc = battery();
    char charge[24];
    if (soc >= 0) snprintf(charge, sizeof charge, "Battery %d%%", soc);
    else strcpy(charge, usb_powered() ? "USB power" : "Battery unknown");
    snprintf(text, 64, "%s  ·  %s", charge,
             !card_device() ? "No SD" : mounted ? "SD mounted" : "SD unmounted");
}

const char *mount_card(void) {
    if (mounted) return NULL;
    struct stat st;
    if ((mkdir(CARD, 0700) && errno != EEXIST) || lstat(CARD, &st) || !S_ISDIR(st.st_mode))
        return "Invalid SD mount point";
    const char *node = card_device();
    if (!node) return "Insert SD card";
    const char *const types[] = {"exfat", "vfat", "ext4", "ntfs"};
    unsigned long flags = MS_NOSUID | MS_NODEV | MS_NOEXEC;
    for (unsigned i = 0; i < sizeof types / sizeof *types; ++i) {
        if ((i < 2 && !mount(node, CARD, types[i], flags, "iocharset=utf8")) ||
            !mount(node, CARD, types[i], flags, NULL)) {
            mounted = 1;
            return NULL;
        }
    }
    return "Cannot mount SD card";
}

const char *eject_card(void) {
    if (!mounted) return NULL;
    if (umount(CARD)) {
        /* Only discard a stale mount after removal. Never call a busy card safe. */
        if (errno == EBUSY || umount2(CARD, MNT_DETACH)) return "Cannot unmount SD";
    }
    mounted = 0;
    return NULL;
}

static int open_log(int flags) {
    int fd = open(LOG_FILE, flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY, 0644);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1) {
        close(fd);
        return -1;
    }
    return fd;
}

static const char *mount_log(void) {
    const char *err = mount_card();
    if (err) return err;
    int log = open_log(O_WRONLY | O_APPEND | O_CREAT);
    if (log >= 0) {
        console = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
        if (console >= 0 && dup2(log, STDERR_FILENO) < 0) {
            close(console);
            console = -1;
        }
        close(log);
    }
    clearerr(stderr);
    fprintf(stderr, "\nDISC recovery: state=%d\n", install_state());
    return NULL;
}

const char *run_job(struct job *job) {
    if (spl_unsafe()) return "Bootloader not verified";
    const char *err = eject_card();
    if (err) return err;
    if (job->op == CHECK_SPL) return spl_review(&job->installed);
    if (job->op == BOOT_MAIN) return os_boot_main();
    if (job->op == BOOT_RECOVERY) return os_boot_recovery();
    if (job->op == AUTO) err = os_auto(mount_log);
    else if (!(err = mount_log())) {
        switch (job->op) {
        case RETRY: err = os_retry(); break;
        case SAVE: err = os_backup(job->sha); break;
        case REVIEW: err = os_review(job->file, job->restore, job->sha); break;
        case APPLY: err = os_apply(job->file, job->restore, job->sha); break;
        case CHANGE_SPL: err = spl_apply(job->installed); break;
        default: err = "Invalid operation"; break;
        }
    }
    fprintf(stderr, "Result: %s\n", err ? err : "verified");
    if (console >= 0) {
        fsync(STDERR_FILENO);
        if (dup2(console, STDERR_FILENO) < 0) close(STDERR_FILENO);
        close(console);
        console = -1;
        clearerr(stderr);
    }
    const char *unmount = eject_card();
    return err ? err : unmount;
}

static int compare_paths(const void *a, const void *b) { return strcmp(a, b); }

static const char *scan(struct listing *files, const char *dir, const char *prefix, int backup) {
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT && *prefix ? NULL : "Cannot open image folder";
    DIR *d = fdopendir(fd);
    if (!d) {
        close(fd);
        return "Cannot read image folder";
    }
    const char *err = NULL;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(d);
        if (!entry) {
            if (errno) err = "Cannot read SD card";
            break;
        }
        const char *name = entry->d_name;
        const char *ext = strrchr(name, '.');
        if (*name == '.' || !ext || strcasecmp(ext, ".squashfs") ||
            !strcasecmp(name, RECOVERY_IMG) || strchr(name, '\\')) continue;
        if (backup && (ext - name != 64 || strspn(name, "0123456789abcdef") != 64)) continue;
        struct stat st;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode)) continue;
        if (files->count == FILE_LIMIT) { err = "Too many images (max 256)"; break; }
        if (strlen(prefix) + strlen(name) >= FILE_BYTES) { err = "Image name too long"; break; }
        /* No controls, invalid UTF-8 or bidi overrides in LVGL labels. */
        const unsigned char *p = (const unsigned char *)name;
        while (*p >= 32 && *p <= 126) ++p;
        if (*p) { err = "Use ASCII image names"; break; }
        char *out = files->path[files->count++];
        strcpy(out, prefix);
        strcat(out, name);
    }
    closedir(d);
    return err;
}

const char *list_files(struct listing *files, int restore) {
    files->count = 0;
    const char *err = mount_card();
    if (!err && restore) err = scan(files, MAIN_BACKUPS, "mainos-backups/", 1);
    if (!err && !restore) err = scan(files, CARD, "", 0);
    if (!err && !restore) err = scan(files, CARD "/" APP_FOLDER, APP_FOLDER "/", 0);
    const char *unmount = eject_card();
    if (err || unmount) return err ? err : unmount;
    if (!files->count) return restore ? "No MainOS backups" : "No .squashfs images";
    qsort(files->path, files->count, sizeof files->path[0], compare_paths);
    return NULL;
}

/* Preserve the raw technician log on disk. Expand names only in the viewer,
 * working backwards so the most recent (and usually decisive) lines fit. */
static void display_log(char *dst, size_t capacity, const char *raw, size_t length) {
    static const char *const names[] = {"SPL", NULL, "MainOS", NULL, "Recovery", "Boot flag"};
    size_t pos = capacity - 1;
    dst[pos] = 0;
    while (length && pos) {
        unsigned char c = raw[--length];
        unsigned index = c - '0';
        if (index < sizeof names / sizeof *names && names[index]) {
            size_t prefix = 0;
            if (length >= 3 && !memcmp(raw + length - 3, "mtd", 3)) prefix = 3;
            else if (length >= 20 && !memcmp(raw + length - 20, "/dev/mtdblock_bbt_ro", 20)) prefix = 20;
            if (prefix) {
                size_t len = strlen(names[index]);
                if (pos < len) break;
                pos -= len;
                memcpy(dst + pos, names[index], len);
                length -= prefix;
                continue;
            }
        }
        dst[--pos] = c == '\n' || (c >= 32 && c <= 126) ? c : '?';
    }
    memmove(dst, dst + pos, capacity - pos);
}

const char *read_log(char *text, size_t capacity) {
    const char *err = mount_card();
    if (err) return err;
    int fd = open_log(O_RDONLY);
    off_t size = fd < 0 ? -1 : lseek(fd, 0, SEEK_END);
    char raw[8192];
    off_t start = size > (off_t)sizeof raw ? size - (off_t)sizeof raw : 0;
    ssize_t n = size > 0 ? pread(fd, raw, sizeof raw, start) : -1;
    if (fd >= 0) close(fd);
    err = eject_card();
    if (n <= 0 || !capacity) return "No recovery log on SD";
    display_log(text, capacity, raw, n);
    return err;
}
