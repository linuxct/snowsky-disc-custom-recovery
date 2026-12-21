/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Standalone MainOS console tool. The current installer applet is not
 * involved. The recovery image is taken only from the SD root and pinned
 * to the exact artifact produced alongside this executable. */
#include "nand.c"
#include "session.h"
/* The imported engine's default stock ID belongs to the installer applet.
 * Use only the exact size and hash of this package's verified OTA base. */
#undef STOCK_SHA
#undef STOCK_SIZE
#include "package.h"
#include "session.c"
#include "slot.h"

int main(int argc, char **argv) {
    enum slot_action action;
    if (argc == 2 && !strcmp(argv[1], "--check")) action = CHECK;
    else if (argc == 2 && !strcmp(argv[1], "--install")) action = INSTALL;
    else if (argc == 2 && !strcmp(argv[1], "--install-and-boot")) action = INSTALL_AND_BOOT;
    else if (argc == 2 && !strcmp(argv[1], "--restore-stock")) action = RESTORE_STOCK;
    else {
        fputs("Usage: disc-install-recovery --check | --install | --install-and-boot | --restore-stock\n", stderr);
        return 2;
    }
    struct stat card, parent;
    if (lstat(CARD, &card) || !S_ISDIR(card.st_mode) || stat(CARD "/..", &parent) ||
        parent.st_dev == card.st_dev) {
        fputs("Mount the SD card at " CARD " first.\n", stderr);
        return 1;
    }
    printf("%s Recovery SHA-256: %s\n", action == RESTORE_STOCK ? "Stock" : "Package",
           action == RESTORE_STOCK ? STOCK_SHA : PACKAGE_SHA);
    if (action != CHECK) {
        if (action == INSTALL_AND_BOOT) puts("After verification, select Recovery for the next boot.");
        fputs("Power loss can break Recovery. Type WRITE RECOVERY to proceed: ", stderr);
        char reply[32];
        if (!isatty(STDIN_FILENO) || !fgets(reply, sizeof reply, stdin) || strcmp(reply, "WRITE RECOVERY\n"))
            return 1;
    }
    const char *err = offline_recovery(action, PACKAGE_SHA);
    if (err) { fprintf(stderr, "Stopped: %s\n", err); return 1; }
    puts(action == CHECK ? "Package verified. No NAND write." : "Recovery verified.");
    if (action == INSTALL_AND_BOOT) puts("Recovery selected. Reboot when ready.");
    return 0;
}
