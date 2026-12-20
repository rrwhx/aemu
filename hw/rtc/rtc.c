/* UTC is anchored once at guest time zero. All RTC frontends share it. */
#include "qemu/osdep.h"
#include "hw/core/machine.h"

#include <time.h>

#define NS_PER_SEC UINT64_C(1000000000)
#define RTC_EPOCH_2025 (UINT64_C(1735689600) * NS_PER_SEC)

bool machine_rtc_init(MachineState* machine, RtcBase base) {
    if (base.mode == RTC_BASE_FIXED) {
        machine->rtc_epoch_ns = base.utc_ns;
    } else if (base.mode == RTC_BASE_DEFAULT && machine_uses_icount(machine)) {
        machine->rtc_epoch_ns = RTC_EPOCH_2025;
    } else {
        struct timespec now;
        if (clock_gettime(CLOCK_REALTIME, &now) < 0) {
            return false;
        }
        machine->rtc_epoch_ns = (uint64_t)now.tv_sec * NS_PER_SEC + now.tv_nsec;
    }
    return true;
}

uint64_t machine_rtc_read_ns(const MachineState* machine) {
    return machine->rtc_epoch_ns + machine_clock_ns(machine);
}
