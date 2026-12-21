/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef SDCR_SNAPSHOT_H
#define SDCR_SNAPSHOT_H
#include <stddef.h>
#include "session.h"

/* A reader only supplies logical bytes. Card paths, size limits, verification
 * and publication belong to the caller, never to the partition reader. */
struct snapshot;
const char *snapshot_append(struct snapshot *out, const void *buf, size_t size);
const char *read_userdata(struct snapshot *out);
const char *read_recovery(struct snapshot *out);

#endif
