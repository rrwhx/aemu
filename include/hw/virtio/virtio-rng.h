#ifndef AEMU_VIRTIO_RNG_H
#define AEMU_VIRTIO_RNG_H

#include "hw/virtio/virtio.h"

bool virtio_rng_init(VirtioDevice* dev);

#endif
