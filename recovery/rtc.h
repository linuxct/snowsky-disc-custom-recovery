/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef DISC_RTC_H
#define DISC_RTC_H

/* UTC: year (2025..2037), month (1..12), day, hour, minute, second. */
struct rtc_date {
    int value[6];
};

/* Always seed the editor. Nonzero asks for setup at startup. */
int rtc_load(struct rtc_date *date);
void rtc_adjust(struct rtc_date *date, int field, int delta);
/* NULL only after both clocks have been set and read back. */
const char *rtc_save(const struct rtc_date *date);

#endif
