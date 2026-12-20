#ifndef AEMU_GUEST_TIMER_H
#define AEMU_GUEST_TIMER_H

#include "hw/core/clock.h"

#include <stdbool.h>
#include <stdint.h>

struct MachineState;
struct CPUState;

typedef void GuestTimerCallback(void* opaque, uint64_t now);
typedef uint64_t GuestTimerIdleDeadline(void* opaque, uint64_t now);

/* A single-threaded virtual timer. The owner embeds the timer and registers
 * it with one machine. Deadlines are absolute machine ticks. The machine
 * keeps armed timers in deadline order so firing only visits expired timers
 * and the next active deadline is O(1). */
typedef struct GuestTimer {
    struct GuestTimer* next; /* Machine registration order. */
    struct GuestTimer* prev;
    struct GuestTimer* active_next; /* Sorted active list. */
    struct GuestTimer* active_prev;
    struct MachineState* machine;
    const char* name;
    GuestTimerCallback* callback;
    /* Optional idle-only deadline when an armed interrupt cannot wake the
     * CPU. UINT64_MAX means no wakeup deadline. */
    GuestTimerIdleDeadline* idle_deadline;
    void* opaque;
    struct CPUState* owner; /* NULL for board and device timers. */
    uint64_t expire;
    bool active;
} GuestTimer;

/* Register embedded storage. Returns false with EEXIST for a registered
 * pointer; callers must not pass it to guest_timer_deinit twice. */
bool guest_timer_init(GuestTimer* timer, struct MachineState* machine, const char* name,
                      GuestTimerCallback* callback, void* opaque);
void guest_timer_deinit(GuestTimer* timer);
/* Arm at an absolute machine tick. UINT64_MAX disarms the timer. */
void guest_timer_mod(GuestTimer* timer, uint64_t deadline);
void guest_timer_del(GuestTimer* timer);
bool guest_timer_pending(const GuestTimer* timer);
uint64_t guest_timer_expire(const GuestTimer* timer);

#endif
