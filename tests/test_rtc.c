/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <linux/rtc.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

enum fault { NONE, MISSING, LEGACY_NODE, UNREADABLE, READ_ONLY, STUCK_RTC, RTC_TICK,
             SYSTEM_DENIED, STUCK_SYSTEM };
static enum fault fault;
static struct rtc_time hardware;
static time_t system_utc;
static int opened, mode, rtc_writes, system_writes;

static int open_test(const char *path, int flags) {
    assert(!opened);
    if (fault == MISSING || (fault == LEGACY_NODE && !strcmp(path, "/dev/rtc0"))) return -1;
    assert(!strcmp(path, fault == LEGACY_NODE ? "/dev/rtc" : "/dev/rtc0"));
    mode = flags & O_ACCMODE;
    opened = 1;
    return 17;
}

static int close_test(int fd) {
    assert(opened && fd == 17);
    opened = 0;
    return 0;
}

static int ioctl_test(int fd, unsigned long request, struct rtc_time *t) {
    assert(opened && fd == 17);
    if (request == RTC_RD_TIME) {
        if (fault == UNREADABLE) return -1;
        *t = hardware;
        return 0;
    }
    assert(request == RTC_SET_TIME && mode == O_RDWR);
    rtc_writes++;
    if (fault == READ_ONLY) return -1;
    if (fault != STUCK_RTC) hardware = *t;
    if (fault == RTC_TICK) {
        /* Leap day at 23:59:59 rolls into March before verification. */
        hardware = (struct rtc_time){.tm_year = 128, .tm_mon = 2, .tm_mday = 1};
    }
    return 0;
}

static time_t time_test(time_t *out) {
    assert(!out);
    return system_utc;
}

static int settime_test(clockid_t clock, const struct timespec *ts) {
    assert(clock == CLOCK_REALTIME && !ts->tv_nsec);
    system_writes++;
    if (fault == SYSTEM_DENIED) return -1;
    if (fault != STUCK_SYSTEM) system_utc = ts->tv_sec;
    return 0;
}

#define open open_test
#define close close_test
#define ioctl ioctl_test
#define time time_test
#define clock_settime settime_test
#include "rtc.c"

static void expect(struct rtc_date date, int year, int month, int day, int h, int m, int s) {
    int fields[] = {year, month, day, h, m, s};
    assert(!memcmp(date.value, fields, sizeof fields));
}

static void calendar(void) {
    struct rtc_date date = {{2025, 1, 1, 0, 0, 0}};
    for (int i = 0; i < 6; i++) rtc_adjust(&date, i, -1);
    expect(date, 2037, 12, 31, 23, 59, 59);
    for (int i = 0; i < 6; i++) rtc_adjust(&date, i, 1);
    expect(date, 2025, 1, 1, 0, 0, 0);

    date = (struct rtc_date){{2028, 1, 31, 17, 58, 59}};
    rtc_adjust(&date, 1, 1);
    expect(date, 2028, 2, 29, 17, 58, 59);
    rtc_adjust(&date, 0, -1);
    expect(date, 2027, 2, 28, 17, 58, 59);
    rtc_adjust(&date, 2, 1);
    rtc_adjust(&date, 5, 1);
    expect(date, 2027, 2, 1, 17, 58, 0);
    date = (struct rtc_date){{2032, 5, 31, 0, 0, 0}};
    rtc_adjust(&date, 1, -1);
    expect(date, 2032, 4, 30, 0, 0, 0);
}

static void startup(void) {
    struct rtc_date date;
    hardware = (struct rtc_time){.tm_year = 120, .tm_mday = 1};
    system_utc = 1767225600; /* Stock init reset the system clock to 2026. */
    assert(rtc_load(&date));
    expect(date, 2026, 1, 1, 0, 0, 0);
    system_utc = 0;
    assert(rtc_load(&date));
    expect(date, 2025, 1, 1, 0, 0, 0);
    hardware = (struct rtc_time){.tm_year = 125, .tm_mon = 1, .tm_mday = 29};
    assert(rtc_load(&date));
    assert(!system_writes);

    fault = LEGACY_NODE;
    hardware = (struct rtc_time){.tm_year = 125, .tm_mday = 1};
    assert(!rtc_load(&date));
    expect(date, 2025, 1, 1, 0, 0, 0);
    assert(system_writes == 1 && system_utc == 1735689600);
    system_utc++;
    assert(!rtc_load(&date) && system_writes == 1);
    hardware.tm_year = 138;
    assert(!rtc_load(&date) && system_writes == 1);
    expect(date, 2025, 1, 1, 0, 0, 1);

    for (int i = 0; i < 2; i++) {
        fault = i ? UNREADABLE : MISSING;
        system_utc = 1835481599;
        assert(!rtc_load(&date));
        expect(date, 2028, 2, 29, 23, 59, 59);
        system_utc = 1577836800;
        assert(rtc_load(&date));
        expect(date, 2025, 1, 1, 0, 0, 0);
    }
    assert(!opened && !rtc_writes && system_writes == 1);
}

static void save(void) {
    struct rtc_date date = {{2028, 2, 29, 23, 59, 59}};
    fault = NONE;
    system_writes = 0;
    struct rtc_date invalid = {{2027, 2, 29, 0, 0, 0}};
    assert(rtc_save(&invalid));
    invalid.value[1] = 0;
    assert(rtc_save(&invalid));
    invalid.value[1] = 1;
    invalid.value[0] = 2038;
    assert(rtc_save(&invalid));
    assert(!rtc_writes && !system_writes);

    assert(!rtc_save(&date));
    assert(hardware.tm_year == 128 && hardware.tm_mon == 1 && hardware.tm_mday == 29);
    assert(hardware.tm_hour == 23 && hardware.tm_min == 59 && hardware.tm_sec == 59);
    assert(system_utc == 1835481599 && rtc_writes == 1 && system_writes == 1);
    fault = RTC_TICK;
    assert(!rtc_save(&date) && system_utc == 1835481600);
    date = (struct rtc_date){{2037, 12, 31, 23, 59, 59}};
    fault = LEGACY_NODE;
    assert(!rtc_save(&date) && system_utc == 2145916799);

    const enum fault errors[] = {MISSING, READ_ONLY, UNREADABLE, STUCK_RTC, SYSTEM_DENIED, STUCK_SYSTEM};
    for (size_t i = 0; i < sizeof errors / sizeof *errors; i++) {
        fault = errors[i];
        hardware = (struct rtc_time){.tm_year = 125, .tm_mday = 1};
        system_utc = 0;
        system_writes = 0;
        const char *error = rtc_save(&date);
        assert(error && *error && strlen(error) <= 28 && !opened && !system_utc);
        if (fault == SYSTEM_DENIED || fault == STUCK_SYSTEM)
            assert(hardware.tm_year == 137 && system_writes == 1 && strstr(error, "system"));
        else
            assert(!system_writes);
    }
}

int main(void) {
    assert(!setenv("TZ", "UTC+8", 1));
    tzset();
    calendar();
    startup();
    save();
    puts("RTC startup, UTC calendar, device and system clock verification passed");
    return 0;
}
