/*
 * The battery-backed clock: an OKI MSM6242B at $DC0000 (the A500's trapdoor
 * expansion and the A2000 have one; here every model does, but the A3000
 * and A4000, which have a Ricoh RP5C01A there: AMI_32BIT builds), as 1.3's
 * SetClock and later Kickstarts' battclock.resource use it.
 *
 * Sixteen 4-bit registers, register n in the low nibble of the bytes at
 * $DC0000 + 4n + 1 and + 3: seconds, minutes, hours, day, month, year (two
 * BCD digits each, units first), the weekday, control D (HOLD, BUSY, IRQ,
 * 30 s adjust), E, F (REST, STOP, 24/12, TEST).
 *
 * The time is the host's local time plus an offset: setting the clock
 * changes the offset, which the board keeps (amiga_config_t.rtc_changed).
 * The board runs the Amiga in real time and takes its clock; the host
 * build, far faster, counts the frames from its start (1.3's SetClock
 * looks for a clock whose seconds move in 1.5 s of the Amiga's time).
 *
 * Kickstart 1.x's SetClock counts years up from 78 to the clock's two
 * digits, so 2000 and later came out as 1978: for it, those years are 100
 * plus the year, the tens digit past 9 (2026: 12 and 6), which it counts
 * right (the registers are 4 bits). Later Kickstarts get plain digits.
 *
 * Before 2000 (amiga_config_t.rtc_before_2000): years from 2000 come out 28
 * years back, or 56, to the last year before 2000 with the same calendar
 * (from 1901 to 2099 every fourth year is a leap year, so 28 years keep
 * the weekdays): 2026 as 1998, 2028 as 1972. Amix takes no year from 2000:
 * its setclk counts years up from 70 and gives date(1) "mmddhhmm126", and
 * date reads two digits as 19yy anyway ("date: bad conversion" at boot).
 * The time of day stays the host's; a time the Amiga sets goes forward by
 * the same years.
 */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "amiga_internal.h"

enum { S1, S10, MI1, MI10, H1, H10, D1, D10, MO1, MO10, Y1, Y10, W, CD, CE, CF };

#define CF_24H      0x04

static struct {
    int64_t offset;
    int64_t start;                  /* (host builds) the host's time at the start */
    uint8_t cd, ce, cf;
    uint8_t digit[13];              /* the time while HOLD is set (or being written) */
    bool held;
    bool written;                   /* a digit written while held: the time to set */
    bool past_99;                   /* years from 2000 as 100 and more (Kickstart 1.x) */
    bool before_2000;               /* years from 2000 as the last one before with their calendar */
#ifdef AMI_32BIT
    bool rp5c01;                    /* Ricoh RP5C01A (A3000/A4000) instead of MSM6242B */
    uint8_t mode;                   /* RP5C01A reg 13: bits 1-0 bank, bit 2 alarm, bit 3 timer en */
    uint8_t alarm[13];              /* RP5C01A Mode 1 regs (reg 10 = 24h, reg 11 = leap year) */
    uint8_t nvram[2][13];           /* RP5C01A Mode 2 & Mode 3 NVRAM (battmem.resource) */
#endif
    void (*changed)(int64_t offset);
} s_rtc;

#define CD_HOLD     0x01

void rtc_init(int64_t offset, void (*changed)(int64_t offset), bool past_99, bool before_2000)
{
    memset(&s_rtc, 0, sizeof(s_rtc));
    s_rtc.past_99 = past_99;
    s_rtc.before_2000 = before_2000;
    s_rtc.offset = offset;
#ifdef ESP_PLATFORM
    s_rtc.start = (int64_t)time(NULL);
#else
    /* the host: AMI_TIME (seconds since 1970) makes runs repeatable (games
     * seeded from the clock: Epsilon 9, Maniac Ball)
     */
    const char *at = getenv("AMI_TIME");
    s_rtc.start = at ? atoll(at) : (int64_t)time(NULL);
#endif
    s_rtc.cf = CF_24H;
#ifdef AMI_32BIT
    s_rtc.rp5c01 = ami.cpu32;
    s_rtc.mode = 0x08;              /* timer enabled, Mode 0 */
    s_rtc.alarm[10] = 0x01;         /* 24-hour mode */
#endif
    s_rtc.changed = changed;
}

/* The clock's time without the offset */
static int64_t base(void)
{
#ifdef ESP_PLATFORM
    return (int64_t)time(NULL);
#else
    return s_rtc.start + ami.frames / amiga_screen_hz();
#endif
}

/* With the years before 2000, how many years back a year after 1999
 * (tm_year: since 1900) shows: 28 for 2000-2027, 56 for 2028-2055 ...
 */
static int shift_years(int tm_year)
{
    return s_rtc.before_2000 && tm_year >= 100 ? 28 * ((tm_year - 100) / 28 + 1) : 0;
}

/* The clock's local time, as the chip shows it */
static void now(struct tm *tm)
{
    time_t t = (time_t)(base() + s_rtc.offset);
    localtime_r(&t, tm);
    tm->tm_year -= shift_years(tm->tm_year);
}

/* A year written (the chip's digits, 0-99; Kickstart 1.x's 100 and more)
 * as tm_year: 1978-2077; with the years before 2000, 1970-1999 taken
 * forward by as many years as the clock now shows back
 */
static int written_year(int year)
{
    if (!s_rtc.before_2000) {
        return year < 78 ? 100 + year : year;
    }
    if (year < 70) {
        return 100 + year;
    }
    if (year >= 100) {
        return year;
    }
    time_t t = (time_t)(base() + s_rtc.offset);
    struct tm tm;
    localtime_r(&t, &tm);
    return year + shift_years(tm.tm_year);
}

static int hour12(int h, bool *pm)
{
    *pm = h >= 12;
    h %= 12;
    return h == 0 ? 12 : h;
}

/* The running time as the chip's digits */
static void digits(uint8_t *d)
{
    struct tm tm;
    now(&tm);
    int year = (s_rtc.past_99 && tm.tm_year >= 100 && tm.tm_year < 160) ? tm.tm_year : tm.tm_year % 100;
    bool pm = false;
    int h = (s_rtc.cf & CF_24H) ? tm.tm_hour : hour12(tm.tm_hour, &pm);
    d[S1] = tm.tm_sec % 10;
    d[S10] = tm.tm_sec / 10;
    d[MI1] = tm.tm_min % 10;
    d[MI10] = tm.tm_min / 10;
    d[H1] = h % 10;
    d[H10] = (h / 10) | (pm ? 4 : 0);
    d[D1] = tm.tm_mday % 10;
    d[D10] = tm.tm_mday / 10;
    d[MO1] = (tm.tm_mon + 1) % 10;
    d[MO10] = (tm.tm_mon + 1) / 10;
    d[Y1] = year % 10;
    d[Y10] = year / 10;
    d[W] = tm.tm_wday;
}

/* The digits written become the time: the offset follows */
static void apply(const uint8_t *d)
{
    struct tm tm = { 0 };
    int h = (d[H10] & 3) * 10 + d[H1];
    if (!(s_rtc.cf & CF_24H)) {
        h = (h % 12) + ((d[H10] & 4) ? 12 : 0);
    }
    int year = d[Y10] * 10 + d[Y1];
    tm.tm_sec = d[S10] * 10 + d[S1];
    tm.tm_min = d[MI10] * 10 + d[MI1];
    tm.tm_hour = h;
    tm.tm_mday = d[D10] * 10 + d[D1];
    tm.tm_mon = d[MO10] * 10 + d[MO1] - 1;
    tm.tm_year = written_year(year);
    tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t == (time_t)-1) {
        return;
    }
    int64_t offset = (int64_t)t - base();
    if (offset != s_rtc.offset) {
        s_rtc.offset = offset;
        if (s_rtc.changed) {
            s_rtc.changed(offset);
        }
    }
}

#ifdef AMI_32BIT
/* RP5C01A Mode 0 order: S1,S10,MI1,MI10,H1,H10, W, D1,D10,MO1,MO10,Y1,Y10 */
static void rp5c01_digits(uint8_t *d)
{
    struct tm tm;
    now(&tm);
    int year = tm.tm_year % 100;
    bool pm = false;
    bool h24 = (s_rtc.alarm[10] & 1) != 0;
    int h = h24 ? tm.tm_hour : hour12(tm.tm_hour, &pm);
    d[0] = tm.tm_sec % 10;
    d[1] = tm.tm_sec / 10;
    d[2] = tm.tm_min % 10;
    d[3] = tm.tm_min / 10;
    d[4] = h % 10;
    d[5] = (h / 10) | (pm ? 2 : 0);
    d[6] = tm.tm_wday;
    d[7] = tm.tm_mday % 10;
    d[8] = tm.tm_mday / 10;
    d[9] = (tm.tm_mon + 1) % 10;
    d[10] = (tm.tm_mon + 1) / 10;
    d[11] = year % 10;
    d[12] = year / 10;
}

static void rp5c01_apply(const uint8_t *d)
{
    struct tm tm = { 0 };
    bool h24 = (s_rtc.alarm[10] & 1) != 0;
    int h = h24 ? (d[5] & 3) * 10 + d[4] : ((d[5] & 1) * 10 + d[4]) % 12 + ((d[5] & 2) ? 12 : 0);
    int year = d[12] * 10 + d[11];
    tm.tm_sec = d[1] * 10 + d[0];
    tm.tm_min = d[3] * 10 + d[2];
    tm.tm_hour = h;
    tm.tm_mday = d[8] * 10 + d[7];
    tm.tm_mon = d[10] * 10 + d[9] - 1;
    tm.tm_year = written_year(year);
    tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t == (time_t)-1) {
        return;
    }
    int64_t offset = (int64_t)t - base();
    if (offset != s_rtc.offset) {
        s_rtc.offset = offset;
        if (s_rtc.changed) {
            s_rtc.changed(offset);
        }
    }
}

static uint8_t rp5c01_read(int reg)
{
    if (reg == CD) {
        return s_rtc.mode;
    }
    if (reg == CE || reg == CF) {
        /* The test and reset registers can only be written: they read 0.
         * Kickstart's battclock.resource tells the chips apart by register
         * 15: the MSM6242B's 24-hour bit read there (it was) made it drive
         * this chip as one, its hold the alarm bank, and the A3000's and
         * A4000's clock came out as 1 January 2028
         */
        return 0;
    }
    int bank = s_rtc.mode & 3;
    if (bank == 0) {
        uint8_t d[13];
        if (s_rtc.held) {
            memcpy(d, s_rtc.digit, sizeof(d));
        } else {
            rp5c01_digits(d);
        }
        return d[reg];
    }
    if (bank == 1) {
        if (reg == 11) {
            struct tm tm;
            now(&tm);
            return (uint8_t)(tm.tm_year & 3);
        }
        return s_rtc.alarm[reg];
    }
    return s_rtc.nvram[bank - 2][reg];
}

static void rp5c01_write(int reg, uint8_t v)
{
    v &= 0x0F;
    if (reg == CD) {
        bool was_en = (s_rtc.mode & 0x08) != 0;
        bool now_en = (v & 0x08) != 0;
        s_rtc.mode = v;
        if (was_en && !now_en) {
            rp5c01_digits(s_rtc.digit);
            s_rtc.held = true;
            s_rtc.written = false;
        } else if (!was_en && now_en && s_rtc.held) {
            s_rtc.held = false;
            if (s_rtc.written) {
                rp5c01_apply(s_rtc.digit);
            }
        }
        return;
    }
    if (reg == CE) {
        s_rtc.ce = v;
        return;
    }
    if (reg == CF) {
        s_rtc.cf = v;
        return;
    }
    int bank = s_rtc.mode & 3;
    if (bank == 0) {
        if (reg == 6) {
            return;                 /* weekday follows date */
        }
        if (s_rtc.held) {
            s_rtc.digit[reg] = v;
            s_rtc.written = true;
        } else {
            uint8_t d[13];
            rp5c01_digits(d);
            d[reg] = v;
            rp5c01_apply(d);
        }
    } else if (bank == 1) {
        /* The alarm bank's registers hold only their bits: 0, 1, 9 and 12
         * none (they read 0). Kickstart's battclock.resource takes the chip
         * for an RP5C01A when the 5 it writes to register 12 there reads
         * back 0
         */
        static const uint8_t bits[13] = { 0, 0, 0xF, 0x7, 0xF, 0x3, 0x7, 0xF, 0x3, 0, 0x1, 0x3, 0 };
        s_rtc.alarm[reg] = v & bits[reg];
    } else {
        s_rtc.nvram[bank - 2][reg] = v;
    }
}
#endif

uint8_t rtc_read(int reg)
{
#ifdef AMI_32BIT
    if (s_rtc.rp5c01) {
        return rp5c01_read(reg);
    }
#endif
    switch (reg) {
    case CD:
        return s_rtc.cd;                        /* never BUSY */
    case CE:
        return s_rtc.ce;
    case CF:
        return s_rtc.cf;
    default: {
        uint8_t d[13];
        if (s_rtc.held) {
            memcpy(d, s_rtc.digit, sizeof(d));
        } else {
            digits(d);
        }
        return d[reg];
    }
    }
}

void rtc_write(int reg, uint8_t v)
{
#ifdef AMI_32BIT
    if (s_rtc.rp5c01) {
        rp5c01_write(reg, v);
        return;
    }
#endif
    v &= 0x0F;
    switch (reg) {
    case CD:
        s_rtc.cd = v & 0x0D;
        if ((v & CD_HOLD) && !s_rtc.held) {
            digits(s_rtc.digit);
            s_rtc.held = true;
            s_rtc.written = false;
        } else if (!(v & CD_HOLD) && s_rtc.held) {
            /* a read under HOLD leaves the time alone (it kept counting) */
            s_rtc.held = false;
            if (s_rtc.written) {
                apply(s_rtc.digit);
            }
        }
        break;
    case CE:
        s_rtc.ce = v;
        break;
    case CF:
        s_rtc.cf = v & 0x0E;        /* (REST: a reset strobe) */
        break;
    case W:
        break;                      /* (the weekday follows the date) */
    default:
        if (s_rtc.held) {
            s_rtc.digit[reg] = v;
            s_rtc.written = true;
        } else {
            uint8_t d[13];
            digits(d);
            d[reg] = v;
            apply(d);
        }
        break;
    }
}
