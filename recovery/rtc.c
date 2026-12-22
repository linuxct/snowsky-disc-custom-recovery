/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/rtc.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "rtc.h"

/* The last complete year representable by Recovery's signed 32-bit time_t. */
enum { FIRST_YEAR = 2025, LAST_YEAR = 2037 };
static const int minimum[] = {FIRST_YEAR, 1, 1, 0, 0, 0};

static int maximum(const int *v, int field) {
    static const int limit[] = {LAST_YEAR, 12, 31, 23, 59, 59};
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (field != 2) return limit[field];
    return days[v[1] - 1] + (v[1] == 2 && v[0] % 4 == 0);
}

static int valid(const struct rtc_date *date) {
    const int *v = date->value;
    for (int i = 0; i < 6; i++)
        if (v[i] < minimum[i] || v[i] > maximum(v, i)) return 0;
    return 1;
}

void rtc_adjust(struct rtc_date *date, int field, int delta) {
    int *v = date->value;
    int high = maximum(v, field);
    v[field] += delta;
    if (v[field] < minimum[field]) v[field] = high;
    if (v[field] > high) v[field] = minimum[field];
    if (field < 2) {
        int last = maximum(v, 2);
        if (v[2] > last) v[2] = last;
    }
}

static time_t seconds(const struct rtc_date *date) {
    const int *v = date->value;
    struct tm utc = {.tm_year = v[0] - 1900, .tm_mon = v[1] - 1, .tm_mday = v[2],
                     .tm_hour = v[3], .tm_min = v[4], .tm_sec = v[5]};
    return timegm(&utc);
}

static int open_rtc(int mode) {
    int fd = open("/dev/rtc0", mode | O_CLOEXEC);
    return fd < 0 ? open("/dev/rtc", mode | O_CLOEXEC) : fd;
}

enum rtc_status { UNAVAILABLE, INVALID, FUTURE, READY };

static enum rtc_status read_rtc(int fd, struct rtc_date *date) {
    struct rtc_time t;
    if (ioctl(fd, RTC_RD_TIME, &t)) return UNAVAILABLE;
    /* Don't ask to reset a newer clock or overflow time_t trying to sync it. */
    if (t.tm_year > LAST_YEAR - 1900) return FUTURE;
    if (t.tm_mon < 0 || t.tm_mon > 11) return INVALID;
    *date = (struct rtc_date){{t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                               t.tm_hour, t.tm_min, t.tm_sec}};
    return valid(date) ? READY : INVALID;
}

/* A clock may tick once between the write and the readback. */
static int matches(time_t expected, time_t actual) {
    return actual == expected || actual == expected + 1;
}

static int sync_system(time_t target) {
    struct timespec ts = {.tv_sec = target};
    return !clock_settime(CLOCK_REALTIME, &ts) && matches(target, time(NULL));
}

int rtc_load(struct rtc_date *date) {
    /* S01time_correct may have advanced only the system clock to 2026. */
    int fd = open_rtc(O_RDONLY);
    enum rtc_status status = fd < 0 ? UNAVAILABLE : read_rtc(fd, date);
    if (fd >= 0) close(fd);
    time_t now = time(NULL);
    if (status == READY) {
        time_t target = seconds(date);
        if ((now < target - 1 || now > target + 1) && !sync_system(target))
            fputs("Cannot sync system clock from RTC\n", stderr);
        return 0;
    }

    struct tm utc;
    int recent = gmtime_r(&now, &utc) && utc.tm_year >= FIRST_YEAR - 1900;
    if (recent && utc.tm_year <= LAST_YEAR - 1900)
        *date = (struct rtc_date){{utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                                   utc.tm_hour, utc.tm_min, utc.tm_sec}};
    else
        *date = (struct rtc_date){{FIRST_YEAR, 1, 1, 0, 0, 0}};
    return status == INVALID || (status == UNAVAILABLE && !recent);
}

const char *rtc_save(const struct rtc_date *date) {
    if (!valid(date)) return "Invalid date or time";
    const int *v = date->value;
    struct rtc_time t = {.tm_year = v[0] - 1900, .tm_mon = v[1] - 1, .tm_mday = v[2],
                         .tm_hour = v[3], .tm_min = v[4], .tm_sec = v[5]};
    int fd = open_rtc(O_RDWR);
    if (fd < 0) return "Cannot open device RTC";
    int written = !ioctl(fd, RTC_SET_TIME, &t);
    struct rtc_date actual;
    int verified = written && read_rtc(fd, &actual) == READY;
    close(fd);
    if (!written) return "Cannot set device RTC";
    if (!verified) return "Cannot read back device RTC";
    time_t target = seconds(&actual);
    if (!matches(seconds(date), target)) return "Device RTC did not match";
    return sync_system(target) ? NULL : "RTC saved; system not synced";
}
