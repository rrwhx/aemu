#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "hw/core/ioport.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

struct IoPoll {
    struct pollfd local[8], *fds;
    unsigned count, capacity;
    uint64_t timeout;
    bool failed;
};

int io_poll_add(IoPoll* poll, int fd, short events) {
    if (poll->count == poll->capacity) {
        if (poll->capacity > INT_MAX / 2) {
            poll->failed = true;
            return -1;
        }
        unsigned capacity = 2 * poll->capacity;
        struct pollfd* fds = malloc(capacity * sizeof(*fds));
        if (!fds) {
            poll->failed = true;
            return -1;
        }
        memcpy(fds, poll->fds, poll->count * sizeof(*fds));
        if (poll->fds != poll->local) {
            free(poll->fds);
        }
        poll->capacity = capacity;
        poll->fds = fds;
    }
    unsigned index = poll->count++;
    poll->fds[index] = (struct pollfd){.fd = fd, .events = events};
    return index;
}

short io_poll_revents(const IoPoll* poll, int index) {
    return index >= 0 && (unsigned)index < poll->count ? poll->fds[index].revents : 0;
}

void io_poll_limit_timeout(IoPoll* poll, uint64_t ns) {
    if (ns < poll->timeout) {
        poll->timeout = ns;
    }
}

static void poll_device(const DeviceState* dev, IoPoll* poll, bool prepare) {
    if (dev->suspended) {
        return;
    }
    if (prepare && dev->ops->poll_prepare) {
        dev->ops->poll_prepare(dev->opaque, poll);
    } else if (!prepare && dev->ops->poll_dispatch) {
        dev->ops->poll_dispatch(dev->opaque, poll);
    }
    for (const DeviceState* c = dev->first_child; c; c = c->next) {
        poll_device(c, poll, prepare);
    }
}

int io_bus_poll(IoBus* bus, int input, uint64_t timeout_ns) {
    IoPoll poll = {.timeout = timeout_ns};
    poll.fds = poll.local;
    poll.capacity = sizeof(poll.local) / sizeof(poll.local[0]);
    if (input >= 0) {
        io_poll_add(&poll, input, POLLIN);
    }
    unsigned count = bus ? bus->device_count : 0;
    for (unsigned i = 0; i < count; i++) {
        poll_device(&bus->devices[i], &poll, true);
    }
    int ready = 0, error = 0;
    if (poll.failed) {
        ready = -1;
        error = ENOMEM;
    } else if (poll.count || poll.timeout) {
        struct timespec timeout = {
            .tv_sec = poll.timeout / 1000000000,
            .tv_nsec = poll.timeout % 1000000000,
        };
        ready = ppoll(poll.fds, poll.count, poll.timeout == UINT64_MAX ? NULL : &timeout, NULL);
        if (ready < 0) {
            error = errno;
        }
    }
    if (ready >= 0) {
        for (unsigned i = 0; i < count; i++) {
            poll_device(&bus->devices[i], &poll, false);
        }
    }
    if (poll.fds != poll.local) {
        free(poll.fds);
    }
    if (ready < 0) {
        errno = error;
    }
    return ready;
}

void work_init(DeferredWork* work, EventLoop* loop, void (*run)(void*), void* opaque) {
    *work = (DeferredWork){.loop = loop, .run = run, .opaque = opaque};
}

static void enqueue(DeferredWork* work) {
    EventLoop* loop = work->loop;
    work->round = loop->round;
    work->prev = loop->tail;
    if (loop->tail) {
        loop->tail->next = work;
    } else {
        loop->head = work;
    }
    loop->tail = work;
    event_loop_notify(loop);
}

static void dequeue(DeferredWork* work) {
    if (work->prev) {
        work->prev->next = work->next;
    } else {
        work->loop->head = work->next;
    }
    if (work->next) {
        work->next->prev = work->prev;
    } else {
        work->loop->tail = work->prev;
    }
    work->prev = work->next = NULL;
}

void work_schedule(DeferredWork* work) {
    if (!work->pending) {
        work->pending = true;
        if (!work->paused) {
            enqueue(work);
        }
    }
}

void work_cancel(DeferredWork* work) {
    if (work->pending && !work->paused) {
        dequeue(work);
    }
    work->pending = false;
}

void work_pause(DeferredWork* work, bool paused) {
    if (work->paused != paused) {
        work->paused = paused;
        if (work->pending) {
            if (paused) {
                dequeue(work);
            } else {
                enqueue(work);
            }
        }
    }
}

void event_loop_dispatch(EventLoop* loop) {
    if (!loop->head) {
        return;
    }
    /* Requeued work belongs to the next round. Another callback may also
     * cancel its peers, so always take the current head. */
    uint64_t round = loop->round++;
    while (loop->head && loop->head->round == round) {
        DeferredWork* work = loop->head;
        work_cancel(work);
        work->run(work->opaque);
    }
}
