#ifndef AEMU_VIRTIO_BLK_H
#define AEMU_VIRTIO_BLK_H

#include "block/block.h"
#include "hw/virtio/virtio.h"

#include <stdint.h>
#include <stdio.h>

typedef struct VirtioBlkConfig {
    BlockOptions disk;
    FILE* trace;
} VirtioBlkConfig;

bool virtio_blk_init(VirtioDevice* dev, const VirtioBlkConfig* config);

#endif
