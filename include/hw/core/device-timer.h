#ifndef AEMU_DEVICE_TIMER_H
#define AEMU_DEVICE_TIMER_H

#include "hw/core/event-loop.h"
#include "hw/core/timer.h"

/* A work callback returns its next delay in guest ticks, or zero when
 * idle. Device state, including queues, stays with the callback owner. */
typedef uint32_t DeviceWork(void* opaque);

typedef struct DeviceTimer {
    GuestTimer guest;
    uint64_t fired_at; /* Time sampled when the work was queued. */
    DeferredWork work;
    DeviceWork* run;
    void* opaque;
    struct DeviceTimer* next; /* Optional list of timers owned by the same device. */
    uint32_t remaining;       /* Ticks to resume when unpaused. */
    bool host_fp, paused;
} DeviceTimer;

bool device_timer_init(MachineState* machine, DeviceTimer* timer, const char* name,
                       DeviceWork* run, void* opaque, bool host_fp);
void device_timer_schedule(DeviceTimer* timer, uint32_t delay);
/* Request work by the next tick without postponing an earlier deadline. */
void device_timer_kick(DeviceTimer* timer);
/* A suspended device retains outstanding work without waking the CPU. */
void device_timer_set_paused(DeviceTimer* timer, bool paused);

static inline bool device_timer_pending(const DeviceTimer* timer) {
    return guest_timer_pending(&timer->guest) || timer->work.pending;
}

static inline void device_timer_cancel(DeviceTimer* timer) {
    work_cancel(&timer->work);
    timer->remaining = 0;
    guest_timer_del(&timer->guest);
}

static inline void device_timer_deinit(DeviceTimer* timer) {
    work_cancel(&timer->work);
    guest_timer_deinit(&timer->guest);
    *timer = (DeviceTimer){0};
}

#endif
