#ifndef AEMU_HW_RTC_MC146818_H
#define AEMU_HW_RTC_MC146818_H

#include "hw/core/machine.h"

typedef struct MC146818State {
    const MachineState* machine;
    uint8_t index;
} MC146818State;

extern const DeviceClass mc146818_io_ops;

#endif
