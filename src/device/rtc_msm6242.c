/*
 * 86Box: OKI MSM6242 RTC and calendar.
 *
 * Commodore PC 10/20-III onboard clock. Register behavior is based on
 * the OKI MSM6242B datasheet FEDL6242B-02 and the PC JX clock model.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/io.h>
#include <86box/timer.h>
#include <86box/nvr.h>
#include <86box/rtc_msm6242.h>

typedef struct msm6242_t {
    nvr_t nvr;
    uint16_t base;
    pc_timer_t periodic_timer;
    pc_timer_t pulse_timer;
    pc_timer_t save_timer;
    uint64_t stopped_us;
    uint8_t hour24;
    uint8_t hold_dirty;
    uint8_t pending_second;
    uint8_t save_pending;
} msm6242_t;

/* SETCLOCK counts years from 1980, which is 80 in struct tm. */
#define MSM6242_YEAR_BASE 80
#define MSM6242_SAVE_DELAY_US 100000ULL

static const uint8_t msm6242_masks[13] = {
    0xf, 7, 0xf, 7, 0xf, 7, 0xf, 3, 0xf, 1, 0xf, 0xf, 7
};

static int
msm6242_pair(const uint8_t *regs, unsigned int index)
{
    return regs[index] + 10 * regs[index + 1];
}

/* Reject an incomplete digit transfer, never normalize its intermediate date.
 * The two-digit calendar uses 1980..2079, including leap year 2000.
 */
static int
msm6242_calendar(msm6242_t *clock, struct tm *tm)
{
    const uint8_t *r = clock->nvr.regs;
    int hour = r[4] + 10 * (r[5] & 3);

    for (unsigned int i = 0; i < 13; i++) {
        if (r[i] & ~msm6242_masks[i])
            return 0;
        if (i != 5 && r[i] > 9)
            return 0;
    }
    if (clock->hour24) {
        if ((r[5] & 4) || hour > 23)
            return 0;
    } else {
        if (hour < 1 || hour > 12)
            return 0;
        hour = (hour % 12) + ((r[5] & 4) ? 12 : 0);
    }
    memset(tm, 0, sizeof(*tm));
    tm->tm_sec = msm6242_pair(r, 0);
    tm->tm_min = msm6242_pair(r, 2);
    tm->tm_hour = hour;
    tm->tm_mday = msm6242_pair(r, 6);
    tm->tm_mon = msm6242_pair(r, 8) - 1;
    tm->tm_year = msm6242_pair(r, 10) + MSM6242_YEAR_BASE;
    tm->tm_wday = r[12];
    return tm->tm_sec < 60 && tm->tm_min < 60 && r[4] <= 9 &&
           tm->tm_mon >= 0 && tm->tm_mon < 12 && tm->tm_wday < 7 &&
           tm->tm_mday >= 1 &&
           tm->tm_mday <= nvr_get_days(tm->tm_mon + 1, tm->tm_year + 1900);
}

static void
msm6242_set_calendar(msm6242_t *clock, const struct tm *tm)
{
    uint8_t *r = clock->nvr.regs;
    int hour = tm->tm_hour;
    int year = (tm->tm_year - MSM6242_YEAR_BASE) % 100;
    if (year < 0)
        year += 100;
    if (!clock->hour24) {
        hour %= 12;
        if (!hour)
            hour = 12;
    }
    r[0] = tm->tm_sec % 10;
    r[1] = tm->tm_sec / 10;
    r[2] = tm->tm_min % 10;
    r[3] = tm->tm_min / 10;
    r[4] = hour % 10;
    r[5] = (hour / 10) | ((!clock->hour24 && tm->tm_hour >= 12) ? 4 : 0);
    r[6] = tm->tm_mday % 10;
    r[7] = tm->tm_mday / 10;
    r[8] = (tm->tm_mon + 1) % 10;
    r[9] = (tm->tm_mon + 1) / 10;
    r[10] = year % 10;
    r[11] = year / 10;
    r[12] = tm->tm_wday;
}

static void
msm6242_save(void *priv)
{
    msm6242_t *clock = priv;
    struct tm tm;

    if (!msm6242_calendar(clock, &tm))
        return;
    nvr_save();
    clock->save_pending = 0;
}

static void
msm6242_queue_save(msm6242_t *clock)
{
    clock->save_pending = 1;
    /* A HOLD can span several writes. Also allow consecutive unheld digit
     * writes to settle before saving the calendar. */
    if (!(clock->nvr.regs[13] & 1))
        timer_set_delay_u64(&clock->save_timer, TIMER_USEC * MSM6242_SAVE_DELAY_US);
}

static void
msm6242_sync(msm6242_t *clock)
{
    struct tm tm;
    if (msm6242_calendar(clock, &tm))
        nvr_time_set(&tm);
}

static void
msm6242_pulse_end(void *priv)
{
    msm6242_t *clock = (msm6242_t *) priv;
    clock->nvr.regs[13] &= ~4;
}

/* MASK inhibits the option's local IRQ flag; ITRPT holds the flag until a
 * software clear, STND makes a 1/128-second pulse. No picint() is involved.
 */
static void
msm6242_event(msm6242_t *clock, unsigned int rate)
{
    uint8_t *r = clock->nvr.regs;
    if ((r[14] & 1) || ((r[14] >> 2) != rate))
        return;
    r[13] |= 4;
    if (!(r[14] & 2))
        timer_set_delay_u64(&clock->pulse_timer, (TIMER_USEC * 15625ULL) / 2);
}

static void
msm6242_periodic(void *priv)
{
    msm6242_t *clock = (msm6242_t *) priv;
    msm6242_event(clock, 0);
    timer_advance_u64(&clock->periodic_timer, TIMER_USEC * 15625ULL);
}

static void
msm6242_periodic_update(msm6242_t *clock)
{
    const uint8_t *r = clock->nvr.regs;
    timer_disable(&clock->periodic_timer);
    if (!(r[15] & 3) && !(r[14] & 0xd))
        timer_set_delay_u64(&clock->periodic_timer, TIMER_USEC * 15625ULL);
}

/* Advance from the device's calendar, not nvr_time_get(): generic NVR ticks
 * its internal clock even while this chip is held/stopped, and its weekday
 * getter recomputes the weekday instead of preserving the guest's digit.
 */
static void
msm6242_advance(msm6242_t *clock)
{
    struct tm tm;
    if (!msm6242_calendar(clock, &tm))
        return;
    if (++tm.tm_sec == 60) {
        tm.tm_sec = 0;
        msm6242_event(clock, 2);
        if (++tm.tm_min == 60) {
            tm.tm_min = 0;
            msm6242_event(clock, 3);
            if (++tm.tm_hour == 24) {
                tm.tm_hour = 0;
                tm.tm_wday = (tm.tm_wday + 1) % 7;
                if (++tm.tm_mday > nvr_get_days(tm.tm_mon + 1, tm.tm_year + 1900)) {
                    tm.tm_mday = 1;
                    if (++tm.tm_mon == 12) {
                        tm.tm_mon = 0;
                        if (++tm.tm_year == MSM6242_YEAR_BASE + 100)
                            tm.tm_year = MSM6242_YEAR_BASE;
                    }
                }
            }
        }
    }
    msm6242_set_calendar(clock, &tm);
    nvr_time_set(&tm);
}

static void
msm6242_tick(nvr_t *nvr)
{
    msm6242_t *clock = (msm6242_t *) nvr->data;
    if (nvr->regs[15] & 3)
        return;
    msm6242_event(clock, 1);
    if (nvr->regs[13] & 1)
        clock->pending_second = 1;
    else
        msm6242_advance(clock);
}

static void
msm6242_release(msm6242_t *clock)
{
    clock->nvr.regs[13] &= ~1;
    if (clock->pending_second && !clock->hold_dirty)
        msm6242_advance(clock);
    clock->pending_second = 0;
    clock->hold_dirty = 0;
    msm6242_sync(clock);
    if (clock->save_pending)
        msm6242_queue_save(clock);
}

static void
msm6242_divider_reset(msm6242_t *clock)
{
    clock->nvr.onesec_cnt = 0;
    clock->stopped_us = 10000;
    clock->pending_second = 0;
    if (!(clock->nvr.regs[15] & 3))
        timer_set_delay_u64(&clock->nvr.onesec_time, TIMER_USEC * 10000ULL);
    msm6242_periodic_update(clock);
}

static void
msm6242_adjust(msm6242_t *clock)
{
    struct tm tm;
    if (!msm6242_calendar(clock, &tm))
        return;
    int carry = tm.tm_sec >= 30;
    tm.tm_sec = carry ? 59 : 0;
    msm6242_set_calendar(clock, &tm);
    if (carry)
        msm6242_advance(clock);
    msm6242_divider_reset(clock);
    if (clock->nvr.regs[13] & 1)
        clock->hold_dirty = 1;
    msm6242_sync(clock);
    msm6242_queue_save(clock);
}

static uint8_t
msm6242_read(uint16_t port, void *priv)
{
    msm6242_t *clock = (msm6242_t *) priv;
    unsigned int index = port - clock->base;
    if (index < 13) {
        uint8_t mask = msm6242_masks[index];
        if (index == 5 && clock->hour24)
            mask &= ~4;
        return clock->nvr.regs[index] & mask;
    }
    /* BUSY is read-only and zero: acquisition and second carries are atomic.
     * 30-second ADJ is a command, not a latched busy interval.
     */
    return clock->nvr.regs[index] & ((index == 13) ? 5 : 15);
}

static void
msm6242_write(uint16_t port, uint8_t value, void *priv)
{
    msm6242_t *clock = (msm6242_t *) priv;
    uint8_t *r = clock->nvr.regs;
    unsigned int index = port - clock->base;
    int changed = 0;
    value &= 15;
    if (index < 13) {
        value &= msm6242_masks[index];
        if (index == 5 && clock->hour24)
            value &= ~4;
        changed = r[index] != value;
        r[index] = value;
        if (r[13] & 1)
            clock->hold_dirty = 1;
        else
            msm6242_sync(clock);
    } else if (index == 13) {
        uint8_t old = r[13];
        /* IRQ FLAG may only be cleared by software, never set by writing 1. */
        r[13] = (old & value & 4) | (value & 1);
        if (!(value & 4))
            timer_disable(&clock->pulse_timer);
        if (!(old & 1) && (value & 1)) {
            timer_disable(&clock->save_timer);
            clock->hold_dirty = 0;
            clock->pending_second = 0;
        }
        if (value & 8)
            msm6242_adjust(clock);
        if ((old & 1) && !(value & 1))
            msm6242_release(clock);
    } else if (index == 14) {
        changed = r[14] != value;
        r[14] = value;
        if (value & 1) {
            r[13] &= ~4;
            timer_disable(&clock->pulse_timer);
        } else if (value & 2)
            timer_disable(&clock->pulse_timer);
        msm6242_periodic_update(clock);
    } else {
        uint8_t old = r[15];
        uint8_t old_hour24 = clock->hour24;
        struct tm tm;
        int valid = msm6242_calendar(clock, &tm);
        if ((old & 1) && !(value & 1)) {
            clock->hour24 = !!(value & 4);
            if (valid)
                msm6242_set_calendar(clock, &tm);
        }
        /* The hour selector is latched on RESET's falling edge. */
        if (!(value & 1))
            value = (value & ~4) | (clock->hour24 ? 4 : 0);
        r[15] = value;
        if (!(old & 3) && (value & 3)) {
            clock->stopped_us = timer_get_remaining_us(&clock->nvr.onesec_time);
            timer_disable(&clock->nvr.onesec_time);
        }
        if ((old ^ value) & 1)
            msm6242_divider_reset(clock);
        if ((old & 3) && !(value & 3))
            timer_set_delay_u64(&clock->nvr.onesec_time, TIMER_USEC * clock->stopped_us);
        if (value & 3) {
            timer_disable(&clock->pulse_timer);
            r[13] &= ~4;
        }
        msm6242_periodic_update(clock);
        msm6242_sync(clock);
        changed = ((old ^ value) & 0x0a) || old_hour24 != clock->hour24;
    }
    if (changed)
        msm6242_queue_save(clock);
}

static void
msm6242_nvr_reset(nvr_t *nvr)
{
    msm6242_t *clock = (msm6242_t *) nvr->data;
    struct tm tm = { 0 };
    memset(nvr->regs, 0, 16);
    nvr->regs[14] = 1;
    nvr->regs[15] = 4;
    clock->hour24 = 1;
    tm.tm_year = MSM6242_YEAR_BASE;
    tm.tm_mon = 0;
    tm.tm_mday = 1;
    tm.tm_wday = 2;
    msm6242_set_calendar(clock, &tm);
}

/* The NVR file records the last powered-on calendar. Its modification time
 * lets a battery-backed board account for time spent powered off. */
static void
msm6242_battery_advance(nvr_t *nvr, struct tm *tm)
{
    FILE *fp = nvr_fopen(nvr->fn, "rb");
    if (!fp)
        return;

#ifdef _WIN32
    struct _stat64 stamp;
    int result = _fstat64(_fileno(fp), &stamp);
#else
    struct stat stamp;
    int result = fstat(fileno(fp), &stamp);
#endif
    fclose(fp);
    if (result || stamp.st_mtime <= 0)
        return;

    double elapsed = difftime(time(NULL), stamp.st_mtime);
    if (elapsed < 1)
        return;

    uint64_t seconds = (uint64_t) elapsed + tm->tm_sec + 60 * tm->tm_min + 3600 * tm->tm_hour;
    uint64_t days = seconds / 86400;
    tm->tm_sec  = seconds % 60;
    tm->tm_min  = (seconds / 60) % 60;
    tm->tm_hour = (seconds / 3600) % 24;
    tm->tm_wday = (tm->tm_wday + days) % 7;

    /* The two-digit calendar repeats after 1980–2079, including 25 leap days. */
    days %= 36525;
    while (days) {
        int remaining = nvr_get_days(tm->tm_mon + 1, tm->tm_year + 1900) - tm->tm_mday;
        if (days <= (unsigned int) remaining) {
            tm->tm_mday += (int) days;
            break;
        }
        days -= remaining + 1;
        tm->tm_mday = 1;
        if (++tm->tm_mon == 12) {
            tm->tm_mon = 0;
            if (++tm->tm_year == MSM6242_YEAR_BASE + 100)
                tm->tm_year = MSM6242_YEAR_BASE;
        }
    }
}

static void
msm6242_nvr_start(nvr_t *nvr)
{
    msm6242_t *clock = (msm6242_t *) nvr->data;
    struct tm tm;
    clock->hour24 = !!(nvr->regs[15] & 4);
    if ((nvr->regs[13] & ~15) || (nvr->regs[14] & ~15) ||
        (nvr->regs[15] & ~15) || !msm6242_calendar(clock, &tm)) {
        msm6242_nvr_reset(nvr);
        nvr->is_new = 1;
    }
    /* Battery persistence is calendar/control state, not an in-flight CPU
     * acquisition. Leave STOP and the programmed output mode intact.
     */
    nvr->regs[13] = 0;
    nvr->regs[15] &= ~1;
    clock->hold_dirty = 0;
    clock->pending_second = 0;
    clock->stopped_us = 10000;
    if (time_sync & TIME_SYNC_ENABLED) {
        /* Keep the chip's own date if asked to. */
        if (time_keep_date && msm6242_calendar(clock, &tm))
            nvr_time_set_date(&tm);
        nvr_time_get(&tm);
        /* Unlike the generic getter's approximation, host tm_wday is not
         * needed here: derive a correct Gregorian weekday once at startup.
         */
        int year = tm.tm_year + 1900;
        int month = tm.tm_mon + 1;
        static const int month_offset[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
        if (month < 3)
            year--;
        tm.tm_wday = (year + year / 4 - year / 100 + year / 400 +
                      month_offset[month - 1] + tm.tm_mday) % 7;
        msm6242_set_calendar(clock, &tm);
    } else if (!nvr->is_new && !(nvr->regs[15] & 2)) {
        msm6242_battery_advance(nvr, &tm);
        msm6242_set_calendar(clock, &tm);
    }
    msm6242_sync(clock);
    nvr->onesec_cnt = 0;
    timer_disable(&nvr->onesec_time);
    if (!(nvr->regs[15] & 2))
        timer_set_delay_u64(&nvr->onesec_time, TIMER_USEC * 10000ULL);
    msm6242_periodic_update(clock);
    if (nvr->is_new)
        msm6242_queue_save(clock);
}

static void *
msm6242_device_init(const device_t *info)
{
    msm6242_t *clock = calloc(1, sizeof(*clock));
    clock->base = info->local;
    clock->nvr.size = 16;
    clock->nvr.irq = -1;
    clock->nvr.data = clock;
    clock->nvr.reset = msm6242_nvr_reset;
    clock->nvr.start = msm6242_nvr_start;
    clock->nvr.tick = msm6242_tick;
    timer_add(&clock->periodic_timer, msm6242_periodic, clock, 0);
    timer_add(&clock->pulse_timer, msm6242_pulse_end, clock, 0);
    timer_add(&clock->save_timer, msm6242_save, clock, 0);
    nvr_init(&clock->nvr);
    return clock;
}

void
msm6242_set_decode(void *priv, int enabled)
{
    msm6242_t *clock = priv;
    if (enabled)
        io_sethandler(clock->base, 16, msm6242_read, NULL, NULL, msm6242_write, NULL, NULL, clock);
    else
        io_removehandler(clock->base, 16, msm6242_read, NULL, NULL, msm6242_write, NULL, NULL, clock);
}

static void
msm6242_device_close(void *priv)
{
    msm6242_t *clock = priv;

    msm6242_set_decode(clock, 0);
    /* The normal machine teardown saves NVR before device_close_all(). */
    timer_disable(&clock->nvr.onesec_time);
    timer_disable(&clock->periodic_timer);
    timer_disable(&clock->pulse_timer);
    timer_disable(&clock->save_timer);
    nvr_close();
    free(clock->nvr.fn);
    free(clock);
}

static void
msm6242_device_reset(void *priv)
{
    msm6242_t *clock = priv;

    if (clock->nvr.regs[13] & 1)
        msm6242_release(clock);
    clock->hold_dirty = 0;
    clock->pending_second = 0;
}

const device_t msm6242_commodore_device = {
    .name          = "OKI MSM6242 RTC",
    .internal_name = "msm6242",
    .init          = msm6242_device_init,
    .close         = msm6242_device_close,
    .reset         = msm6242_device_reset
};
