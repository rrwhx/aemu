#ifndef AEMU_GUEST_CLOCK_H
#define AEMU_GUEST_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

typedef struct MachineState MachineState;

uint64_t machine_clock_ns(const MachineState* machine);
uint64_t machine_clock_read(const MachineState* machine);

/* The board supplies the hardware counter rate. Only embedding APIs
 * measure time directly in instructions per tick. */
typedef struct GuestClock {
    uint32_t frequency;
    unsigned reference_divisor;
} GuestClock;

enum { ICOUNT_MAX_SHIFT = 10 };

typedef struct RtcBase {
    enum { RTC_BASE_DEFAULT,
           RTC_BASE_UTC,
           RTC_BASE_FIXED } mode;
    uint64_t utc_ns;
} RtcBase;

typedef struct IcountConfig {
    bool enabled;
    uint8_t shift; /* Each retired instruction advances time by 2^shift ns. */
    bool sleep;
} IcountConfig;

/* Host time accumulates while running in normal mode, or only while
 * halted with icount sleep=on. Fast-forwarding adds to the same offset. */
typedef struct VirtualClock {
    uint64_t elapsed_ns;  /* Saved guest time plus any subsequent idle waits. */
    uint64_t base_icount; /* Instruction count at the last restore. */
    uint64_t host_start_ns;
    bool running;
} VirtualClock;

uint64_t host_monotonic_ns(void);
void virtual_clock_resume(VirtualClock* clock);
void virtual_clock_pause(VirtualClock* clock);
uint64_t virtual_clock_read(const VirtualClock* clock);

typedef struct GuestTimerSample {
    bool asserted;
    uint64_t delay; /* Ticks until the next rising edge, or UINT64_MAX. */
} GuestTimerSample;

/* Compare a counter against a register in that counter's own tick domain. */
static inline GuestTimerSample guest_timer_sample(uint64_t counter, uint64_t compare,
                                                  bool enabled) {
    bool asserted = enabled && counter >= compare;
    return (GuestTimerSample){
        .asserted = asserted,
        .delay = enabled && !asserted ? compare - counter : UINT64_MAX,
    };
}

/* A counter with an offset can wrap before the machine clock does.
 * A falling edge matters while running, but cannot wake an idle CPU. */
uint64_t guest_timer_compare_deadline(uint64_t now, uint64_t counter, uint64_t compare,
                                      bool idle);

/* Deadlines for countdown timers use UINT64_MAX to represent an unarmed timer. */
static inline bool guest_timer_due(uint64_t now, uint64_t deadline) {
    return deadline != UINT64_MAX && now >= deadline;
}

/* Advance a due periodic timer without losing its phase on a late poll. */
uint64_t guest_timer_periodic_next(uint64_t now, uint64_t deadline, uint64_t period);

uint64_t guest_ticks_from_ns(uint64_t ns, uint32_t frequency);

/* Round absolute deadlines up, preserving fractional hardware ticks. */
uint64_t guest_ns_from_ticks(uint64_t ticks, uint32_t frequency);
uint64_t guest_icount_ns(uint64_t instructions, unsigned shift, uint64_t offset_ns);
uint64_t guest_icount_deadline(uint64_t deadline_ns, unsigned shift, uint64_t offset_ns);

#endif
