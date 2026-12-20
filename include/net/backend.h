#ifndef AEMU_NET_BACKEND_H
#define AEMU_NET_BACKEND_H

#include "hw/core/ioport.h"

#include <stddef.h>
#include <netinet/in.h>

enum { NET_FRAME_MAX = 65536,
       NET_SLIRP_GUEST = 0x0a00020f };

typedef struct NetForward {
    struct in_addr host, guest;
    uint16_t host_port, guest_port;
    bool udp;
    struct NetForward* next;
} NetForward;

typedef struct NetBackend NetBackend;
typedef void (*NetReceive)(void* opaque, const uint8_t* data, size_t size);

typedef struct NetOptions {
    int fd; /* -1 selects user-mode networking. */
    bool host_loopback;
    NetForward* forwards;
} NetOptions;

typedef struct NetBackendOps {
    void (*send)(NetBackend* backend, const uint8_t* data, size_t size);
    void (*poll_prepare)(NetBackend* backend, IoPoll* poll);
    void (*poll_dispatch)(NetBackend* backend, const IoPoll* poll);
    void (*destroy)(NetBackend* backend);
} NetBackendOps;

struct NetBackend {
    const NetBackendOps* ops;
    NetReceive receive;
    void* opaque;
};

NetBackend* net_backend_open(const NetOptions* opts, NetReceive receive, void* opaque);
bool net_slirp_available(void);
NetBackend* net_slirp_open(const NetOptions* opts, NetReceive receive, void* opaque);

#endif
