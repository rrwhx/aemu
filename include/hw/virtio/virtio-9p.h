#ifndef AEMU_VIRTIO_9P_H
#define AEMU_VIRTIO_9P_H

#include "hw/virtio/virtio.h"

bool virtio_9p_init(VirtioDevice* dev, const char* directory, const char* tag, bool writable);

#endif
