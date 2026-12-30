/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef RECOVERY_PLATFORM_H
#define RECOVERY_PLATFORM_H

/* Initialize the display before opening buttons and optional touch.
 * Only volume navigation repeats. Short POWER (NAV_BACK) is optional.
 * Drain held keys/touch on page changes with platform_release.
 * Only the main thread may call LVGL. */
enum key { NAV_NONE, NAV_PREV, NAV_NEXT, NAV_SELECT, NAV_BACK, NAV_LOST };
int platform_open(void);
int platform_open_controls(void);
enum key platform_poll(void);
void platform_release(void);
int platform_ready(void);
const char *platform_mask_rom(void);
void platform_close(void);

#endif
