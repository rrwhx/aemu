#include "hw/core/clock.h"
#include "exec/exec-events.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define NS_PER_SECOND UINT64_C(1000000000)

uint64_t guest_timer_compare_deadline(uint64_t now, uint64_t counter, uint64_t compare,
                                      bool idle) {
    if (counter < compare) {
        return exec_icount_after(now, compare - counter);
    }
    return !idle && compare ? exec_icount_after(now, -counter) : UINT64_MAX;
}

uint64_t guest_timer_periodic_next(uint64_t now, uint64_t deadline, uint64_t period) {
    return exec_icount_after(now, period - (now - deadline) % period);
}

uint64_t guest_ticks_from_ns(uint64_t ns, uint32_t frequency) {
    return ns / NS_PER_SECOND * frequency + ns % NS_PER_SECOND * frequency / NS_PER_SECOND;
}

uint64_t host_monotonic_ns(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        perror("guest clock");
        exit(EXIT_FAILURE);
    }
    return (uint64_t)now.tv_sec * NS_PER_SECOND + now.tv_nsec;
}

void virtual_clock_resume(VirtualClock* clock) {
    clock->host_start_ns = host_monotonic_ns();
    clock->running = true;
}

uint64_t virtual_clock_read(const VirtualClock* clock) {
    return clock->running ? exec_icount_after(clock->elapsed_ns, host_monotonic_ns() - clock->host_start_ns)
                          : clock->elapsed_ns;
}

void virtual_clock_pause(VirtualClock* clock) {
    clock->elapsed_ns = virtual_clock_read(clock);
    clock->running = false;
}

uint64_t guest_ns_from_ticks(uint64_t ticks, uint32_t frequency) {
    if (ticks == UINT64_MAX) {
        return UINT64_MAX;
    }
    uint64_t seconds = ticks / frequency;
    uint64_t ns = (ticks % frequency * NS_PER_SECOND + frequency - 1) / frequency;
    return seconds > (UINT64_MAX - ns) / NS_PER_SECOND ? UINT64_MAX : seconds * NS_PER_SECOND + ns;
}

uint64_t guest_icount_ns(uint64_t instructions, unsigned shift, uint64_t offset_ns) {
    return instructions > ((UINT64_MAX - offset_ns) >> shift) ? UINT64_MAX : offset_ns + (instructions << shift);
}

uint64_t guest_icount_deadline(uint64_t deadline_ns, unsigned shift, uint64_t offset_ns) {
    if (deadline_ns == UINT64_MAX) {
        return UINT64_MAX;
    }
    if (deadline_ns <= offset_ns) {
        return 0;
    }
    return 1 + ((deadline_ns - offset_ns - 1) >> shift);
}
