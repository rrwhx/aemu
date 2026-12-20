#ifndef AEMU_IRQ_H
#define AEMU_IRQ_H

#include <stdbool.h>
#include <stdint.h>

typedef void (*qemu_irq_handler)(void* opaque, int n, int level);
typedef struct IRQState {
    qemu_irq_handler handler;
    void* opaque;
    int n;
    const char* target;
} IRQState;

/* The board binds a source to one input. Devices copy the endpoint, while
 * the machine owns the wire and its diagnostic state. */
typedef struct IRQLine {
    const char* source;
    IRQState sink;
    uint64_t assertions;
    bool level;
} IRQLine;
typedef struct IRQState* qemu_irq;

static inline void qemu_set_irq(qemu_irq irq, int level) {
    if (!irq || !irq->handler) {
        return;
    }
    irq->handler(irq->opaque, irq->n, level);
}

static inline void qemu_irq_raise(qemu_irq irq) {
    qemu_set_irq(irq, 1);
}

static inline void qemu_irq_lower(qemu_irq irq) {
    qemu_set_irq(irq, 0);
}

#endif
