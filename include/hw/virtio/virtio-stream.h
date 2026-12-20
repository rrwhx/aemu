#ifndef AEMU_VIRTIO_STREAM_H
#define AEMU_VIRTIO_STREAM_H

#include "hw/virtio/virtio.h"

/* A single console or guest-initiated vsock service over an AF_UNIX stream. */
bool virtio_stream_init(VirtioDevice* dev, DeviceKind kind, int fd, const char* path,
                        uint32_t cid, uint32_t port);

#endif
