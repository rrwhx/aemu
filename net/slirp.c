#include "qemu/osdep.h"
#include "net/backend.h"

bool net_slirp_available(void) {
#ifdef HAVE_LIBSLIRP
    return true;
#else
    return false;
#endif
}

#ifdef HAVE_LIBSLIRP
#include <poll.h>
#include <libslirp.h>
#include <time.h>

#if SLIRP_CHECK_VERSION(4, 9, 0)
typedef slirp_os_socket SlirpPollSocket;
#else
typedef int SlirpPollSocket;
#define slirp_pollfds_fill_socket slirp_pollfds_fill
#define register_poll_socket register_poll_fd
#define unregister_poll_socket unregister_poll_fd
#endif

typedef struct SlirpTimer {
    struct SlirpTimer* next;
    SlirpTimerCb callback;
    void* opaque;
    int64_t deadline;
} SlirpTimer;

typedef struct SlirpBackend {
    NetBackend backend;
    Slirp* slirp;
    SlirpTimer* timers;
} SlirpBackend;

static int64_t clock_ns(void* opaque) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static ssize_t send_packet(const void* data, size_t size, void* opaque) {
    SlirpBackend* s = opaque;
    s->backend.receive(s->backend.opaque, data, size);
    return size;
}

static void guest_error(const char* message, void* opaque) {
    fprintf(stderr, "virtio-net: %s\n", message);
}

static void* timer_new(SlirpTimerCb callback, void* data, void* opaque) {
    SlirpBackend* s = opaque;
    SlirpTimer* timer = malloc(sizeof(*timer));
    if (!timer) {
        return NULL;
    }
    *timer = (SlirpTimer){s->timers, callback, data, INT64_MAX};
    s->timers = timer;
    return timer;
}

static void timer_free(void* data, void* opaque) {
    SlirpBackend* s = opaque;
    SlirpTimer* timer = data;
    SlirpTimer** slot = &s->timers;
    while (*slot && *slot != timer) {
        slot = &(*slot)->next;
    }
    if (*slot) {
        *slot = timer->next;
        free(timer);
    }
}

static void timer_mod(void* data, int64_t expire_time, void* opaque) {
    SlirpTimer* timer = data;
    timer->deadline = expire_time;
}

/* The single-threaded device loop asks slirp for its fds before each poll. */
static void poll_socket_event(SlirpPollSocket fd, void* opaque) {
}
static void notify(void* opaque) {
}

static int add_poll(SlirpPollSocket fd, int flags, void* opaque) {
    short events = 0;
    if (flags & SLIRP_POLL_IN) {
        events |= POLLIN;
    }
    if (flags & SLIRP_POLL_OUT) {
        events |= POLLOUT;
    }
    if (flags & SLIRP_POLL_PRI) {
        events |= POLLPRI;
    }
    return io_poll_add(opaque, fd, events);
}

static int revents(int index, void* opaque) {
    short events = io_poll_revents(opaque, index);
    int flags = 0;
    if (events & POLLIN) {
        flags |= SLIRP_POLL_IN;
    }
    if (events & POLLOUT) {
        flags |= SLIRP_POLL_OUT;
    }
    if (events & POLLPRI) {
        flags |= SLIRP_POLL_PRI;
    }
    if (events & (POLLERR | POLLNVAL)) {
        flags |= SLIRP_POLL_ERR;
    }
    if (events & POLLHUP) {
        flags |= SLIRP_POLL_HUP;
    }
    return flags;
}

static void slirp_send(NetBackend* backend, const uint8_t* data, size_t size) {
    SlirpBackend* s = (SlirpBackend*)backend;
    slirp_input(s->slirp, data, size);
}

static void slirp_prepare(NetBackend* backend, IoPoll* poll) {
    SlirpBackend* s = (SlirpBackend*)backend;
    uint32_t timeout = UINT32_MAX;
    slirp_pollfds_fill_socket(s->slirp, &timeout, add_poll, poll);
    int64_t now = clock_ns(s) / 1000000;
    for (const SlirpTimer* timer = s->timers; timer; timer = timer->next) {
        int64_t delay = MAX(timer->deadline - now, 0);
        if (delay < timeout) {
            timeout = delay;
        }
    }
    if (timeout != UINT32_MAX) {
        io_poll_limit_timeout(poll, (uint64_t)timeout * 1000000);
    }
}

static SlirpTimer* expired_timer(SlirpBackend* s, int64_t now) {
    for (SlirpTimer* timer = s->timers; timer; timer = timer->next) {
        if (timer->deadline <= now) {
            return timer;
        }
    }
    return NULL;
}

static void slirp_dispatch(NetBackend* backend, const IoPoll* poll) {
    SlirpBackend* s = (SlirpBackend*)backend;
    slirp_pollfds_poll(s->slirp, 0, revents, (void*)poll);
    SlirpTimer* timer;
    int64_t now = clock_ns(s) / 1000000;
    while ((timer = expired_timer(s, now))) {
        timer->deadline = INT64_MAX;
        timer->callback(timer->opaque);
    }
}

static void slirp_destroy(NetBackend* backend) {
    SlirpBackend* s = (SlirpBackend*)backend;
    slirp_cleanup(s->slirp);
    while (s->timers) {
        timer_free(s->timers, s);
    }
    free(s);
}

NetBackend* net_slirp_open(const NetOptions* opts, NetReceive receive, void* opaque) {
    static const NetBackendOps ops = {
        .send = slirp_send,
        .poll_prepare = slirp_prepare,
        .poll_dispatch = slirp_dispatch,
        .destroy = slirp_destroy,
    };
    static const SlirpCb callbacks = {
        .send_packet = send_packet,
        .guest_error = guest_error,
        .clock_get_ns = clock_ns,
        .timer_new = timer_new,
        .timer_free = timer_free,
        .timer_mod = timer_mod,
        .register_poll_socket = poll_socket_event,
        .unregister_poll_socket = poll_socket_event,
        .notify = notify,
    };
    SlirpBackend* s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->backend = (NetBackend){.ops = &ops, .receive = receive, .opaque = opaque};
    SlirpConfig config = {
        .version = SLIRP_CHECK_VERSION(4, 9, 0) ? 6 : 1,
        .in_enabled = true,
        .disable_host_loopback = !opts->host_loopback,
        .vnetwork = {.s_addr = htonl(0x0a000200)},
        .vnetmask = {.s_addr = htonl(0xffffff00)},
        .vhost = {.s_addr = htonl(0x0a000202)},
        .vdhcp_start = {.s_addr = htonl(NET_SLIRP_GUEST)},
        .vnameserver = {.s_addr = htonl(0x0a000203)},
    };
    s->slirp = slirp_new(&config, &callbacks, s);
    if (!s->slirp) {
        free(s);
        errno = EIO;
        return NULL;
    }
    for (const NetForward* rule = opts->forwards; rule; rule = rule->next) {
        if (slirp_add_hostfwd(s->slirp, rule->udp, rule->host, rule->host_port,
                              rule->guest, rule->guest_port) < 0) {
            fprintf(stderr, "cannot forward %s host port %u to guest port %u\n",
                    rule->udp ? "UDP" : "TCP", rule->host_port, rule->guest_port);
            slirp_destroy(&s->backend);
            errno = EADDRINUSE;
            return NULL;
        }
    }
    return &s->backend;
}
#else
NetBackend* net_slirp_open(const NetOptions* opts, NetReceive receive, void* opaque) {
    errno = ENOSYS;
    return NULL;
}
#endif
