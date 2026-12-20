#ifndef AEMU_VIRTIO_NET_H
#define AEMU_VIRTIO_NET_H

#include "hw/virtio/virtio.h"
#include "net/backend.h"

bool virtio_net_init(VirtioDevice* dev, const NetOptions* opts);

#endif
