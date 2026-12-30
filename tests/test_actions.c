/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Real image checks, request codec and card publication. Model a single
 * logical NAND block, interruptible selector writes and the boot probe. */
#define CARD "card"
#define STATE_DIR "state"
#define image_check_written_main probe_main
#include "actions.c"
#include <assert.h>
#include <ftw.h>

#define INSTALL APP_FOLDER "/new.squashfs"
#define SOURCE CARD "/" INSTALL
#define OTHER CARD "/" RETRY_IMG

struct nand { int open; };
static struct nand system_slot, selector;
static unsigned char installed[BLOCK_SIZE_BYTES], incoming[BLOCK_SIZE_BYTES];
static int recovery, fail_flag = -1, low_power, lose_power, interrupted, bad_boot;
static int erases, probes, digests, copies, oversized;
static int unsupported;

const char *image_nand_check(int recovery_slot) {
    assert(!recovery_slot);
    return unsupported ? "Unsupported NAND" : NULL;
}

const char *check_power(void) { return low_power ? "Low power" : NULL; }

const char *nand_open(struct nand **n, enum partition part, FILE *log) {
    (void)log;
    assert(part == PART_MAIN || part == PART_OTA);
    *n = part == PART_MAIN ? &system_slot : &selector;
    assert(!(*n)->open);
    (*n)->open = 1;
    return NULL;
}

void nand_close(struct nand *n) {
    if (!n) return;
    assert(n->open);
    n->open = 0;
}

const char *nand_fits(struct nand *n, uint64_t size) {
    assert(n == &system_slot && n->open);
    return size && size <= sizeof installed ? NULL : "Does not fit";
}

const char *nand_main_size(struct nand *n, uint32_t *size) {
    assert(n == &system_slot && n->open);
    if (!oversized) return image_main_span(installed, sizeof installed, size);
    *size = MAIN_MAX + BLOCK_SIZE_BYTES;
    return NULL;
}

const char *nand_backup_digest(struct nand *n, uint64_t size, unsigned char sha[SHA_LEN]) {
    assert(n == &system_slot && n->open && size == sizeof installed);
    ++digests;
    return hash_block(installed, size, sha) ? "Hash failed" : NULL;
}

const char *nand_backup(struct nand *n, int out_fd, uint64_t size) {
    assert(n == &system_slot && n->open && size == sizeof installed);
    ++copies;
    return write(out_fd, installed, size) == (ssize_t)size ? NULL : "Short copy";
}

const char *nand_flag(struct nand *n, int value) {
    assert(n == &selector && n->open && !low_power);
    if (fail_flag == value) return "Flag write failed";
    recovery = value;
    return NULL;
}

const char *nand_flash(struct nand *n, const struct image *img,
                       const char *(*begin)(void *), void *context) {
    assert(n == &system_slot && n->open && recovery && begin);
    const char *err = image_read_block(img, 0, incoming);
    if (err || !memcmp(installed, incoming, sizeof installed)) return err;
    low_power = lose_power;
    err = begin(context);
    low_power = 0;
    if (err) return err;
    assert(install_state() == RUNNING);
    ++erases;
    memset(installed, 0xff, sizeof installed);
    if (interrupted) return "Interrupted erase";
    memcpy(installed, incoming, sizeof installed);
    return NULL;
}

const char *probe_main(void) {
    assert(!system_slot.open && recovery);
    ++probes;
    return bad_boot ? "No init" : NULL;
}

static void save(const char *path, const void *buf, size_t size) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    assert(fd >= 0 && write(fd, buf, size) == (ssize_t)size && !close(fd));
}

static unsigned char sample[BLOCK_SIZE_BYTES], recovery_image[BLOCK_SIZE_BYTES];
static int unstable, archived;
const char *read_recovery(struct snapshot *out) {
    return snapshot_append(out, recovery_image, sizeof recovery_image);
}

const char *read_userdata(struct snapshot *out) {
    unsigned char b = unstable && ++archived == 2 ? 2 : 1;
    const char *err = snapshot_append(out, "data", 4);
    return err ? err : snapshot_append(out, &b, 1);
}

static void archives(void) {
    unsigned char sha[SHA_LEN];
    struct snapshot bounded = {.limit = 4, .fd = -1};
    assert(snapshot_append(&bounded, "large", 5));
    assert(archive_backup(BACKUP_SPL, sha) && archive_backup(BACKUP_MAIN, sha));
    low_power = 1;
    assert(archive_backup(BACKUP_USERDATA, sha));
    low_power = 0;
    assert(!mkdir(CARD "/backup", 0700) && !symlink("../../state", CARD "/backup/userdata"));
    assert(archive_backup(BACKUP_USERDATA, sha) && !unlink(CARD "/backup/userdata"));
    unstable = 1;
    assert(archive_backup(BACKUP_USERDATA, sha));
    assert(!rmdir(CARD "/backup/userdata")); /* No partial archive, even hidden. */
    unstable = 0;
    assert(!archive_backup(BACKUP_USERDATA, sha));
    char hex[65], file[BACKUP_PATH], path[sizeof CARD + BACKUP_PATH];
    sha_text(sha, hex);
    assert(!backup_find(BACKUP_USERDATA, ".ubifs", hex, file));
    snprintf(path, sizeof path, CARD "/%s", file);
    int fd = open(path, O_RDONLY);
    char bytes[8];
    assert(fd >= 0 && read(fd, bytes, sizeof bytes) == 5 && !memcmp(bytes, "data\1", 5) && !close(fd));
    assert(os_review(path + sizeof CARD, 1, sha));
    assert(!archive_backup(BACKUP_USERDATA, sha));
    save(path, "keep", 4);
    assert(!archive_backup(BACKUP_USERDATA, sha));
    fd = open(path, O_RDONLY);
    assert(fd >= 0 && read(fd, bytes, sizeof bytes) == 4 && !memcmp(bytes, "keep", 4) && !close(fd));
    assert(!archive_backup(BACKUP_RECOVERY, sha));
    sha_text(sha, hex);
    assert(!backup_find(BACKUP_RECOVERY, ".squashfs", hex, file));
    snprintf(path, sizeof path, CARD "/%s", file);
    assert(!access(path, F_OK) && os_review(path + sizeof CARD, 1, sha));
    assert(os_review(path + sizeof CARD, 0, sha));
    assert(!erases && !recovery && !selector.open && !system_slot.open);
}

#define TAG (BLOCK_SIZE_BYTES - 1)
static void payload(unsigned char *buf, unsigned char tag) {
    memcpy(buf, sample, sizeof sample);
    buf[TAG] = tag; /* Distinguish snapshots without corrupting filesystem metadata. */
}

static void legacy(enum install_state state, const unsigned char sha[SHA_LEN]) {
    struct request req = {.magic = "DISC-v1", .path = INSTALL,
                          .size = BLOCK_SIZE_BYTES, .state = state};
    memcpy(req.sha, sha, SHA_LEN);
    unsigned char *checksum = (unsigned char *)&req + offsetof(struct request, backup_size);
    assert(!digest_request(&req, offsetof(struct request, backup_size), checksum));
    save(REQUEST, &req, 248);
}

static const char *mount_failed(void) {
    assert(install_state() == CHECKING);
    return "No card";
}

static const char *mounted(void) {
    assert(install_state() == CHECKING && !recovery);
    return NULL;
}

static int cleanup(const char *path, const struct stat *st, int type, struct FTW *info) {
    (void)st;
    (void)type;
    (void)info;
    return remove(path);
}

int main(void) {
    FILE *f = fopen(".build/recovery/sample.squashfs", "rb");
    assert(f && fread(sample, 1, sizeof sample, f) > 96 && !fclose(f));
    f = fopen(".build/recovery/sample-recovery.squashfs", "rb");
    assert(f && fread(recovery_image, 1, sizeof recovery_image, f) > 96 && !fclose(f));
    char dir[] = "/tmp/disc-actions-XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir) && !mkdir(CARD, 0700) && !mkdir(STATE_DIR, 0700));
    unsigned char a[SHA_LEN], b[SHA_LEN], c[SHA_LEN], sha[SHA_LEN];
    archives();
    payload(installed, 'A');
    payload(incoming, 'C');
    save(OTHER, incoming, sizeof incoming);
    assert(!os_review(RETRY_IMG, 0, c));
    assert(!symlink(".", CARD "/" APP_FOLDER));
    assert(os_review(APP_FOLDER "/" RETRY_IMG, 0, sha));
    assert(!unlink(CARD "/" APP_FOLDER) && !mkdir(CARD "/" APP_FOLDER, 0700));
    assert(!symlink("../" RETRY_IMG, SOURCE) && os_review(INSTALL, 0, sha));
    assert(!unlink(SOURCE) && !mkfifo(SOURCE, 0600) && os_review(INSTALL, 0, sha));
    assert(!unlink(SOURCE));
    save(SOURCE, "not squashfs", 12);
    assert(os_review(INSTALL, 0, sha));
    payload(incoming, 'B');
    save(SOURCE, incoming, sizeof incoming);
    assert(!os_review(INSTALL, 0, b));
    char hex[65];
    sha_text(c, hex);
    save(SOURCE ".sha256", hex, 64);
    assert(os_review(INSTALL, 0, sha) && os_apply(INSTALL, 0, b));
    assert(!unlink(SOURCE ".sha256"));
    assert(os_review(APP_FOLDER "/../" RETRY_IMG, 0, sha));
    assert(os_review(INSTALL, 1, sha) && os_review(RETRY_IMG, 1, sha));
    assert(!unlink(SOURCE) && !link(OTHER, SOURCE));
    assert(os_apply(INSTALL, 0, b) && !erases && install_state() == NO_REQUEST);
    assert(!unlink(SOURCE));
    save(SOURCE, incoming, sizeof incoming);

    oversized = 1;
    assert(os_backup(sha) && !digests);
    oversized = 0;
    assert(!os_backup(a) && !os_backup(sha) && !memcmp(sha, a, SHA_LEN) && copies == 2);
    sha_text(a, hex);
    char restore[BACKUP_PATH], snapshot[sizeof CARD + BACKUP_PATH];
    assert(!backup_find(BACKUP_MAIN, ".squashfs", hex, restore));
    snprintf(snapshot, sizeof snapshot, CARD "/%s", restore);
    assert(os_review(NULL, 1, sha) && os_apply(NULL, 1, a));
    assert(!os_review(restore, 1, sha) && !memcmp(sha, a, SHA_LEN));
    assert(os_review(restore, 0, sha));
    save(snapshot, incoming, sizeof incoming);
    assert(os_review(restore, 1, sha) && !os_backup(sha) && copies == 3);
    assert(os_apply(restore, 1, a) && !erases);
    save(snapshot, installed, sizeof installed);
    /* A digest-correct partition dump is not a logical snapshot. */
    assert(!mkdir(MAIN_BACKUPS, 0700));
    save(MAIN_BACKUPS "/dump", installed, sizeof installed);
    assert(!truncate(MAIN_BACKUPS "/dump", 2 * BLOCK_SIZE_BYTES));
    struct image dump;
    assert(!image_open(&dump, MAIN_BACKUPS "/dump", MAIN_MAX));
    close(dump.fd);
    sha_text(dump.sha, hex);
    char padded[SNAPSHOT_PATH_SIZE];
    snprintf(padded, sizeof padded, MAIN_BACKUPS "/%s.squashfs", hex);
    assert(!rename(MAIN_BACKUPS "/dump", padded));
    assert(os_review(padded + sizeof CARD, 1, sha));

    unsupported = 1;
    assert(os_apply(INSTALL, 0, b) && !erases && !recovery && install_state() == NO_REQUEST);
    unsupported = 0;
    fail_flag = 1;
    assert(os_apply(INSTALL, 0, b) && !erases && install_state() == CHECKING);
    assert(!os_boot_main() && install_state() == NO_REQUEST);
    fail_flag = -1;
    interrupted = 1;
    assert(os_apply(INSTALL, 0, b) && recovery && erases == 1);
    assert(main_backup_sha(sha) && !memcmp(sha, a, SHA_LEN));
    assert(!os_review(NULL, 1, sha) && !memcmp(sha, a, SHA_LEN) && copies == 3);
    assert(guard_userdata_boot(0));
    int before = digests;
    assert(os_backup(sha) && os_boot_main() && os_auto(mounted));
    assert(archive_backup(BACKUP_USERDATA, sha) && archive_backup(BACKUP_RECOVERY, sha));
    interrupted = 0;
    assert(!unlink(SOURCE) && !link(OTHER, SOURCE));
    assert(os_retry() && erases == 1 && recovery);
    bad_boot = 1;
    assert(os_apply(RETRY_IMG, 0, c) && installed[TAG] == 'C' && recovery && probes == 1);
    assert(main_backup_sha(sha) && !memcmp(sha, a, SHA_LEN));
    bad_boot = 0;
    assert(!unlink(SOURCE));
    payload(incoming, 'B');
    save(SOURCE, incoming, sizeof incoming);
    assert(!os_retry() && installed[TAG] == 'B' && !recovery && digests == before);
    assert(install_state() == NO_REQUEST && os_retry());

    fail_flag = 0;
    assert(os_apply(restore, 1, a) && recovery && installed[TAG] == 'A');
    assert(main_backup_sha(sha) && !memcmp(sha, b, SHA_LEN));
    /* Valid on-card hash, but not the rollback saved for this transaction. */
    assert(os_review(restore, 1, sha) && os_apply(restore, 1, a));
    fail_flag = -1;
    assert(!os_retry() && !recovery && install_state() == NO_REQUEST);

    legacy(READY, b);
    assert(os_auto(mount_failed) && os_auto(mounted) && install_state() == CHECKING);
    lose_power = 1;
    assert(os_apply(RETRY_IMG, 0, c) && recovery && installed[TAG] == 'A');
    assert(install_state() == CHECKING);
    lose_power = 0;
    assert(!os_retry() && installed[TAG] == 'B' && !recovery);
    legacy(RUNNING, b);
    before = digests;
    memset(installed, 0xff, sizeof installed);
    assert(os_apply(restore, 1, a) && recovery == 0 && digests == before);
    assert(os_boot_main() && !os_retry() && installed[TAG] == 'B' && digests == before);
    legacy(READY, b);
    assert(!os_auto(mounted) && installed[TAG] == 'B' && !recovery);
    legacy(READY, b);
    assert(!os_boot_recovery() && recovery && install_state() == CHECKING);
    low_power = 1;
    assert(os_boot_main() && recovery && install_state() == CHECKING);
    low_power = 0;
    assert(!os_boot_main() && !recovery && install_state() == NO_REQUEST);
    /* The locator survives interrupted writes beyond the old 159-byte
     * request limit, but does not permit a different path after restart. */
    #define SUB "firmware/archives/"
    #define LONG_NAME "a-very-long-image-name-that-does-not-fit-in-an-applet-request-" \
                      "01234567890123456789012345678901234567890123456789012345678901234567890123456789.squashfs"
    assert(!mkdir(CARD "/firmware", 0700) && !mkdir(CARD "/firmware/archives", 0700));
    save(CARD "/" SUB LONG_NAME, sample, sizeof sample);
    assert(!os_review(SUB LONG_NAME, 0, sha));
    assert(!rename(CARD "/firmware", CARD "/moved"));
    assert(!symlink("moved", CARD "/firmware") && os_apply(SUB LONG_NAME, 0, sha));
    assert(!unlink(CARD "/firmware") && !rename(CARD "/moved", CARD "/firmware"));
    assert(os_review("/firmware/archives/" LONG_NAME, 0, a));
    assert(os_review("firmware//archives/" LONG_NAME, 0, a));
    assert(os_review("firmware/./archives/" LONG_NAME, 0, a));
    assert(!symlink("../" LONG_NAME, CARD "/" SUB LONG_NAME ".sha256"));
    assert(os_apply(SUB LONG_NAME, 0, sha) && !unlink(CARD "/" SUB LONG_NAME ".sha256"));
    assert(install_state() == NO_REQUEST);
    interrupted = 1;
    assert(os_apply(SUB LONG_NAME, 0, sha) && install_state() == RUNNING);
    interrupted = 0;
    before = erases;
    save(SOURCE_FILE, INSTALL, strlen(INSTALL));
    assert(os_retry() && erases == before);
    save(SOURCE_FILE, SUB LONG_NAME, strlen(SUB LONG_NAME));
    save(CARD "/" SUB LONG_NAME, recovery_image, sizeof recovery_image);
    assert(os_retry() && erases == before);
    save(CARD "/" SUB LONG_NAME, sample, sizeof sample);
    assert(!os_retry() && !memcmp(installed, sample, sizeof installed));
    /* Names don't tell us which OS the filesystem boots. */
    save(CARD "/" SUB "recovery-copy.mtd", recovery_image, sizeof recovery_image);
    assert(os_review(SUB "recovery-copy.mtd", 1, sha));
    assert(!hash_block(recovery_image, sizeof recovery_image, sha));
    before = erases;
    assert(os_apply(SUB "recovery-copy.mtd", 1, sha) && erases == before);
    payload(incoming, 'A');
    save(CARD "/" SUB "recovery-copy.mtd", incoming, sizeof incoming);
    assert(!os_review(SUB "recovery-copy.mtd", 1, sha));
    interrupted = 1;
    assert(os_apply(SUB "recovery-copy.mtd", 1, sha) && install_state() == RUNNING);
    interrupted = 0;
    assert(!os_retry() && installed[TAG] == 'A' && access(SOURCE_FILE, F_OK) < 0);
    /* Existing applet requests can select a hash-named loose file. */
    struct request automatic = {.magic = "DISC-v2", .state = READY, .size = sizeof installed};
    memcpy(automatic.sha, b, SHA_LEN);
    sha_text(b, hex);
    snprintf(automatic.path, sizeof automatic.path, "%s.squashfs", hex);
    char automatic_path[sizeof CARD + sizeof automatic.path];
    snprintf(automatic_path, sizeof automatic_path, CARD "/%s", automatic.path);
    assert(!link(SOURCE, automatic_path) && !publish_request(&automatic));
    assert(!os_auto(mounted) && installed[TAG] == 'B' && !recovery);
    interrupted = 1;
    assert(os_apply(RETRY_IMG, 0, c) && install_state() == RUNNING);
    interrupted = 0;
    assert(!os_review(NULL, 1, sha) && !memcmp(sha, b, SHA_LEN));
    assert(!os_apply(NULL, 1, b) && installed[TAG] == 'B' && !recovery);
    assert(!guard_userdata_boot(0) && recovery);
    assert(!os_boot_main() && !recovery);
    save(REQUEST, "torn", 4);
    assert(os_boot_main() && os_backup(sha) && os_retry() && os_apply(INSTALL, 0, b));
    assert(!selector.open && !system_slot.open && install_state() == INVALID_REQUEST);
    assert(!chdir("/") && !nftw(dir, cleanup, 8, FTW_DEPTH | FTW_PHYS));
    return 0;
}
