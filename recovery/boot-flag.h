/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef DISC_BOOT_FLAG_H
#define DISC_BOOT_FLAG_H

#include <stdio.h>
#include <string.h>

/* The original and patched SPL both boot MainOS for the factory record.
 * Don't infer permission to erase Recovery from the SPL's fallback on
 * arbitrary bytes. Only add the 256-byte record captured on stock DISC. */
static inline const char *require_main_boot(const unsigned char *page, FILE *log) {
    const char *name = NULL;
    if (!memcmp(page, "ota:kernel2", 11)) {
        if (log) fputs("Boot flag: ota:kernel2 (Recovery pending)\n", log);
        return "Recovery boot pending";
    }
    if (!memcmp(page, "ota:kernel", 10) && (page[10] == ' ' || page[10] == 0)) {
        name = "ota:kernel";
    } else if (!memcmp(page, "ota:backup", 10)) {
        unsigned i = 10;
        while (i < 256 && page[i] == ' ') ++i;
        if (i == 256) name = "ota:backup";
    }
    if (!name) {
        if (log) {
            fputs("Boot flag: unrecognized, prefix=", log);
            for (unsigned i = 0; i < 11; ++i) fprintf(log, "%02x", page[i]);
            fputc('\n', log);
        }
        return "Unknown boot flag";
    }
    if (log) fprintf(log, "Boot flag: %s (MainOS)\n", name);
    return NULL;
}

#endif
