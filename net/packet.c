#include "qemu/osdep.h"
#include "net/backend.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>

typedef struct PacketSocket {
    NetBackend backend;
    int fd, poll_index;
    bool closed;
    uint8_t rx[NET_FRAME_MAX];
} PacketSocket;

static void socket_send(NetBackend* backend, const uint8_t* data, size_t size) {
    PacketSocket* s = (PacketSocket*)backend;
    if (!s->closed) {
        send(s->fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL);
    }
}

static void socket_poll_prepare(NetBackend* backend, IoPoll* poll) {
    PacketSocket* s = (PacketSocket*)backend;
    s->poll_index = s->closed ? -1 : io_poll_add(poll, s->fd, POLLIN);
}

static void socket_poll_dispatch(NetBackend* backend, const IoPoll* poll) {
    PacketSocket* s = (PacketSocket*)backend;
    short events = io_poll_revents(poll, s->poll_index);
    if (events & POLLIN) {
        for (unsigned n = 0; n < 32; n++) {
            ssize_t len = recv(s->fd, s->rx, sizeof(s->rx), MSG_DONTWAIT | MSG_TRUNC);
            if (len <= 0) {
                break;
            }
            if (len <= sizeof(s->rx)) {
                backend->receive(backend->opaque, s->rx, len);
            }
        }
    }
    if (events & (POLLERR | POLLHUP | POLLNVAL)) {
        s->closed = true;
    }
}

static void socket_destroy(NetBackend* backend) {
    PacketSocket* s = (PacketSocket*)backend;
    close(s->fd);
    free(s);
}

static NetBackend* socket_open(int fd, NetReceive receive, void* opaque) {
    static const NetBackendOps ops = {
        .send = socket_send,
        .poll_prepare = socket_poll_prepare,
        .poll_dispatch = socket_poll_dispatch,
        .destroy = socket_destroy,
    };
    int type;
    socklen_t len = sizeof(type);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) < 0) {
        return NULL;
    }
    struct sockaddr_storage peer;
    len = sizeof(peer);
    if (getpeername(fd, (struct sockaddr*)&peer, &len) < 0) {
        return NULL;
    }
    if (peer.ss_family != AF_UNIX || (type != SOCK_DGRAM && type != SOCK_SEQPACKET)) {
        errno = EINVAL;
        return NULL;
    }
    PacketSocket* s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (s->fd < 0) {
        free(s);
        return NULL;
    }
    s->backend = (NetBackend){.ops = &ops, .receive = receive, .opaque = opaque};
    return &s->backend;
}

NetBackend* net_backend_open(const NetOptions* opts, NetReceive receive, void* opaque) {
    return opts->fd == -1 ? net_slirp_open(opts, receive, opaque) : socket_open(opts->fd, receive, opaque);
}
