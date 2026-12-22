/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Same device lock, CW221X bus and GPIO fallback as the pinned engine. */
#include "device.c"
#include <errno.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include "storage.h"
#include "card.h"
#include "snapshot.h"
#include "stock-id.h"

#define LOG_FILE CARD "/disc-recovery.log"
static int mounted;
static int console = -1;

int card_mounted(void) { return mounted; }

/* The ordinary lock requires a mounted UBIFS. Only a specifically marked,
 * interrupted volume may enter the restore-only loop without that mount. */
const char *recovery_lock(void) {
    if (!userdata_interrupted()) return device_lock(1);
    if (!correct_root(1)) return "Wrong running slot";
    int fd = open("/tmp/disc-install.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return "Cannot lock installer";
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGQUIT);
    sigaddset(&block, SIGHUP);
    sigaddset(&block, SIGTERM);
    if (flock(fd, LOCK_EX | LOCK_NB) || sigprocmask(SIG_BLOCK, &block, &original)) {
        close(fd);
        return "Cannot lock restore";
    }
    lock_fd = fd;
    recovery_locked = 1;
    return NULL;
}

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
    if (userdata_interrupted()) fputs("\nDISC recovery: userdata offline\n", stderr);
    else fprintf(stderr, "\nDISC recovery: state=%d\n", install_state());
    return NULL;
}

static const char *restore_partition(struct job *job) {
    struct image img;
    const char *err;
    if (job->target == BACKUP_RECOVERY && !strcmp(job->file, "recovery-backup.mtd")) {
        err = image_open_backup(&img, BACKUP, RECOVERY_STOCK_BYTES);
        if (err) return err;
        char hex[65];
        sha_text(img.sha, hex);
        if (strcmp(hex, RECOVERY_STOCK_SHA)) err = "Invalid stock Recovery";
    } else {
        err = backup_open(&img, job->target, job->file);
        if (err) return err;
    }
    int apply = job->op == APPLY;
    if (!err && apply && memcmp(job->sha, img.sha, SHA_LEN)) err = "Backup changed on SD";
    if (!err && !userdata_interrupted() && install_state() != NO_REQUEST) err = "OS installation pending";
    if (!err && apply) err = check_power();
    if (!err) {
        switch (job->target) {
        case BACKUP_SPL: {
            enum boot_image live;
            err = spl_check_copy(&img, &live);
            if (!err && ((!strcmp(job->file, "stock-spl.bin") && live != BOOT_CUSTOM) ||
                         (!strcmp(job->file, "custom-spl.bin") && live != BOOT_STOCK)))
                err = "Wrong SPL backup";
            if (!err && apply && live != job->installed) err = "SPL changed since approval";
            if (!err && apply) err = spl_restore(&img);
            if (!err) job->installed = live;
            break;
        }
        case BACKUP_RECOVERY: err = apply ? recovery_restore(&img) : recovery_check(&img); break;
        case BACKUP_USERDATA: err = apply ? userdata_restore(&img) : userdata_check(&img); break;
        default: err = "Invalid restore target"; break;
        }
    }
    if (!err && !apply) memcpy(job->sha, img.sha, SHA_LEN);
    close(img.fd);
    return err;
}

const char *run_job(struct job *job) {
    if (spl_unsafe()) return "SPL not verified";
    int restoring = job->restore && (job->op == REVIEW || job->op == APPLY);
    if (userdata_interrupted() && !(restoring && job->target == BACKUP_USERDATA))
        return "Finish userdata restore";
    if (recovery_incomplete() && job->op != BOOT_MAIN && !(restoring && job->target == BACKUP_RECOVERY))
        return "Finish Recovery restore";
    const char *err = eject_card();
    if (err) return err;
    if (job->op == BOOT_MAIN) return os_boot_main();
    if (job->op == BOOT_RECOVERY) return os_boot_recovery();
    if (job->op == CHECK_SPL) {
        (void)mount_log(); /* A read-only check can still run without an SD card. */
        err = spl_review(&job->installed);
        if (!err && job->restore && job->installed == BOOT_CUSTOM)
            err = spl_review_backup(job->sha, job->rescue);
    } else if (job->op == AUTO) err = os_auto(mount_log);
    else if (!(err = mount_log())) {
        if (restoring && job->target != BACKUP_MAIN) err = restore_partition(job);
        else switch (job->op) {
        case RETRY: err = os_retry(); break;
        case SAVE:
            if (job->target == BACKUP_MAIN) err = os_backup(job->sha);
            else if (job->target == BACKUP_SPL) err = spl_backup(&job->installed, job->sha);
            else err = archive_backup(job->target, job->sha);
            break;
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
    /* After replacing SDCR, stay on the MainOS-only exit screen even
     * when the SD is busy. restart() must still eject it before reboot. */
    if (!err && job->op == APPLY && job->target == BACKUP_RECOVERY) return NULL;
    return err ? err : unmount;
}

static int compare_entries(const void *a, const void *b) {
    const struct card_entry *x = a, *y = b;
    if (x->folder != y->folder) return y->folder - x->folder;
    int order = strcasecmp(x->name, y->name);
    return order ? order : strcmp(x->name, y->name);
}

static const char *scan(struct listing *files, const char *folder, int filter) {
    int fd = card_folder(folder, strlen(folder));
    if (fd < 0) {
        files->missing = errno == ENOENT;
        return "Cannot open SD folder";
    }
    struct stat root;
    DIR *d = fstat(fd, &root) ? NULL : fdopendir(fd);
    if (!d) {
        close(fd);
        return "Cannot read SD folder";
    }
    const char *err = NULL;
    int capacity = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(d);
        if (!entry) {
            if (errno) err = "Cannot read SD card";
            break;
        }
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        struct stat st;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) || st.st_dev != root.st_dev) continue;
        int directory = S_ISDIR(st.st_mode);
        if (!directory) {
            if (!S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > (off_t)MAIN_MAX) continue;
            if (filter) {
                if (!backup_candidate(filter - 1, folder, name)) continue;
            } else if (!candidate(name, 0) || backup_timestamp(name) || !strncasecmp(folder, "backup/", 7)) continue;
            if (filter <= BACKUP_MAIN + 1) {
                int image = openat(fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY);
                if (image < 0) continue;
                const char *invalid = inspect_main(image, st.st_size, NULL, filter);
                close(image);
                if (invalid) continue;
            }
        }
        if (strlen(name) > NAME_MAX) { err = "SD name too long"; break; }
        if (files->count == capacity) {
            /* Do not silently truncate listings or hold an open directory
             * while waiting for input or after SD replacement. */
            if (capacity == 16384) { err = "Too many entries in folder"; break; }
            capacity = capacity ? capacity * 2 : 16;
            void *more = realloc(files->entries, capacity * sizeof *files->entries);
            if (!more) { err = "Out of memory"; break; }
            files->entries = more;
        }
        struct card_entry *item = &files->entries[files->count++];
        strcpy(item->name, name);
        item->folder = directory;
    }
    closedir(d);
    return err;
}

const char *list_files(struct listing *files, const char *folder, int filter) {
    *files = (struct listing){0};
    const char *err = mount_card();
    if (!err) err = scan(files, folder, filter);
    const char *unmount = eject_card();
    if (err || unmount) {
        free(files->entries);
        if (unmount) files->missing = 0;
        return unmount ? unmount : err;
    }
    if (files->count > 1) qsort(files->entries, files->count, sizeof *files->entries, compare_entries);
    return NULL;
}

/* Preserve the raw technician log on disk. Expand names only in the viewer,
 * working backwards so the most recent (and usually decisive) lines fit. */
static void display_log(char *dst, size_t capacity, const char *raw, size_t length) {
    static const char *const names[] = {"SPL", NULL, "MainOS", NULL, "Recovery", "Boot flag", NULL, "Userdata"};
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
