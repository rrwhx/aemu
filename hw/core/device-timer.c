/* Bounded device work shares the machine's timer and idle-wakeup path. */
#include "qemu/osdep.h"
#include "exec/exec-events.h"
#include "hw/core/device-timer.h"
#include "hw/core/machine.h"
#include <fenv.h>

static void arm(DeviceTimer* timer, uint64_t now, uint32_t delay) {
    if (timer->paused) {
        timer->remaining = delay;
        guest_timer_del(&timer->guest);
        return;
    }
    guest_timer_mod(&timer->guest, delay ? exec_icount_after(now, delay) : UINT64_MAX);
}

void device_timer_schedule(DeviceTimer* timer, uint32_t delay) {
    work_cancel(&timer->work);
    arm(timer, machine_clock_read(timer->guest.machine), delay);
}

void device_timer_kick(DeviceTimer* timer) {
    if (timer->paused) {
        timer->remaining = 1;
        return;
    }
    if (timer->work.pending) {
        return;
    }
    uint64_t next = exec_icount_after(machine_clock_read(timer->guest.machine), 1);
    if (next < guest_timer_expire(&timer->guest)) {
        guest_timer_mod(&timer->guest, next);
    }
}

void device_timer_set_paused(DeviceTimer* timer, bool paused) {
    if (timer->paused == paused) {
        return;
    }
    timer->paused = paused;
    if (paused && device_timer_pending(timer)) {
        /* Work already queued has no active timer. Resume it next tick. */
        uint64_t now = machine_clock_read(timer->guest.machine);
        uint64_t deadline = guest_timer_expire(&timer->guest);
        device_timer_cancel(timer);
        timer->remaining = deadline != UINT64_MAX && deadline > now ? deadline - now : 1;
    } else if (!paused && timer->remaining) {
        uint32_t remaining = timer->remaining;
        timer->remaining = 0;
        device_timer_schedule(timer, remaining);
    }
}

static void timer_fire(void* opaque, uint64_t now) {
    DeviceTimer* timer = opaque;
    if (!timer->work.pending) {
        timer->fired_at = now;
        work_schedule(&timer->work);
    }
}

static void run_work(void* opaque) {
    DeviceTimer* timer = opaque;
    /* A core-library caller may use a non-default rounding mode or have
     * enabled traps. Keep device arithmetic and its exceptions local. */
    fenv_t saved;
    if (timer->host_fp) {
        fegetenv(&saved);
        fesetenv(FE_DFL_ENV);
    }
    uint32_t delay = timer->run(timer->opaque);
    if (timer->host_fp) {
        fesetenv(&saved);
    }
    arm(timer, timer->fired_at, delay);
}

bool device_timer_init(MachineState* machine, DeviceTimer* timer, const char* name,
                       DeviceWork* run, void* opaque, bool host_fp) {
    /* Register first so duplicate storage fails before replacing live state. */
    if (!guest_timer_init(&timer->guest, machine, name, timer_fire, timer)) {
        return false;
    }
    timer->fired_at = 0;
    timer->run = run;
    timer->opaque = opaque;
    timer->next = NULL;
    timer->remaining = 0;
    timer->host_fp = host_fp;
    timer->paused = false;
    work_init(&timer->work, &machine->events, run_work, timer);
    return true;
}
