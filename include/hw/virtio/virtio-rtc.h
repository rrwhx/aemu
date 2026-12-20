#ifndef AEMU_VIRTIO_RTC_H
#define AEMU_VIRTIO_RTC_H

#include "hw/core/machine.h"
#include "hw/virtio/virtio.h"

bool virtio_rtc_init(VirtioDevice* dev, MachineState* machine);

#endif
