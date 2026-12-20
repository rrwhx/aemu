#ifndef AEMU_EVENT_LOOP_H
#define AEMU_EVENT_LOOP_H

#include <stdbool.h>
#include <stdint.h>

typedef struct IoPoll IoPoll;
typedef struct DeferredWork DeferredWork;
typedef struct EventLoop {
    DeferredWork *head, *tail;
    uint64_t round;
    void (*notify)(void* opaque);
    void* opaque;
    uint64_t device_deadline, console_deadline;
} EventLoop;

/* New work and a change of the earliest timer both invalidate the CPU's
 * next event boundary. A loop driven directly by its owner needs no hook. */
static inline void event_loop_notify(EventLoop* loop) {
    if (loop->notify) {
        loop->notify(loop->opaque);
    }
}

/* One item per source. Scheduling again while queued coalesces kicks.
 * A suspended source remembers its request without keeping the CPU awake. */
struct DeferredWork {
    EventLoop* loop;
    void (*run)(void*);
    void* opaque;
    DeferredWork *next, *prev;
    uint64_t round;
    bool pending, paused;
};

void work_init(DeferredWork* work, EventLoop* loop, void (*run)(void*), void* opaque);
void work_schedule(DeferredWork* work);
void work_cancel(DeferredWork* work);
void work_pause(DeferredWork* work, bool paused);
void event_loop_dispatch(EventLoop* loop);

int io_poll_add(IoPoll* poll, int fd, short events);
short io_poll_revents(const IoPoll* poll, int index);
void io_poll_limit_timeout(IoPoll* poll, uint64_t ns);
struct IoBus;
int io_bus_poll(struct IoBus* bus, int input, uint64_t timeout_ns);

#endif
