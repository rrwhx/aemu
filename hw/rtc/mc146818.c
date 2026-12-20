/* Read-only MC146818-compatible PC calendar, BCD in 24-hour UTC. */
#include "hw/rtc/mc146818.h"
#include "migration/stream.h"

#include <time.h>

enum {
    RTC_SECONDS = 0x00,
    RTC_MINUTES = 0x02,
    RTC_HOURS = 0x04,
    RTC_DAY_OF_WEEK = 0x06,
    RTC_DAY_OF_MONTH = 0x07,
    RTC_MONTH = 0x08,
    RTC_YEAR = 0x09,
    RTC_REG_A = 0x0a,
    RTC_REG_B = 0x0b,
    RTC_REG_C = 0x0c,
    RTC_REG_D = 0x0d,
    RTC_CENTURY = 0x32,
};

static uint8_t bcd(unsigned value) {
    return (value / 10 << 4) | (value % 10);
}

static uint8_t cmos_read(const MC146818State* rtc) {
    switch (rtc->index) {
    case RTC_REG_A:
        return 0x26; /* 32 kHz divider, no update in progress */
    case RTC_REG_B:
        return 0x02; /* 24-hour BCD, interrupts disabled */
    case RTC_REG_C:
        return 0; /* No pending interrupts */
    case RTC_REG_D:
        return 0x80; /* Valid time and battery */
    }

    time_t seconds = machine_rtc_read_ns(rtc->machine) / UINT64_C(1000000000);
    struct tm utc;
    if (!gmtime_r(&seconds, &utc)) {
        return 0;
    }
    switch (rtc->index) {
    case RTC_SECONDS:
        return bcd(utc.tm_sec);
    case RTC_MINUTES:
        return bcd(utc.tm_min);
    case RTC_HOURS:
        return bcd(utc.tm_hour);
    case RTC_DAY_OF_WEEK:
        return bcd(utc.tm_wday + 1);
    case RTC_DAY_OF_MONTH:
        return bcd(utc.tm_mday);
    case RTC_MONTH:
        return bcd(utc.tm_mon + 1);
    case RTC_YEAR:
        return bcd((utc.tm_year + 1900) % 100);
    case RTC_CENTURY:
        return bcd((utc.tm_year + 1900) / 100);
    default:
        return 0;
    }
}

static IoResult cmos_io_read(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    const MC146818State* rtc = opaque;
    *value = offset ? cmos_read(rtc) : rtc->index;
    return IO_OK;
}

static IoResult cmos_io_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    MC146818State* rtc = opaque;
    if (!offset) {
        rtc->index = value & 0x7f; /* Bit 7 controls NMI on a physical PC. */
    }
    return IO_OK;
}

static int cmos_checkpoint(void* opaque, FILE* stream, bool save) {
    MC146818State* rtc = opaque;
    CKPT_FIELD(rtc->index);
    return rtc->index < 128 ? 0 : -EINVAL;
}

static void cmos_reset(void* opaque) {
    MC146818State* rtc = opaque;
    rtc->index = 0;
}

const DeviceClass mc146818_io_ops = {
    .access = {
        .read = cmos_io_read,
        .write = cmos_io_write,
        .widths = IO_WIDTH_1,
    },
    .checkpoint_policy = IO_CHECKPOINT_SAVED,
    .reset = cmos_reset,
    .checkpoint_id = "cmos",
    .checkpoint = cmos_checkpoint,
};
