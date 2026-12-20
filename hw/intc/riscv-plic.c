/*
 * RISC-V platform-level interrupt controller
 *
 * Copyright (c) 2003-2004 Fabrice Bellard
 * Copyright (c) 2008 Citrix Systems, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "migration/checkpoint.h"
#include "hw/intc/riscv-plic.h"
#include "qemu/host-utils.h"

enum {
    PLIC_SOURCE_COUNT = 32, /* Source zero is reserved. */
    PLIC_CONTEXT_COUNT = 2, /* Hart 0 machine and supervisor contexts. */
    PLIC_MAX_PRIORITY = 15,
};

struct PlicState {
    uint32_t priority[PLIC_SOURCE_COUNT];
    uint32_t pending, claimed, levels;
    uint32_t enable[PLIC_CONTEXT_COUNT], threshold[PLIC_CONTEXT_COUNT];
    IRQState output[PLIC_CONTEXT_COUNT];
};

static unsigned plic_best_irq(const PlicState *plic, unsigned context, uint32_t priority)
{
    unsigned best = 0;
    uint32_t candidates = plic->pending & plic->enable[context];
    while (candidates) {
        unsigned irq = ctz32(candidates);
        candidates &= candidates - 1;
        if (plic->priority[irq] > priority) {
            priority = plic->priority[irq];
            best = irq;
        }
    }
    return best;
}

static void plic_update(PlicState *plic)
{
    for (unsigned i = 0; i < PLIC_CONTEXT_COUNT; i++) {
        qemu_set_irq(&plic->output[i], plic_best_irq(plic, i, plic->threshold[i]) != 0);
    }
}

void riscv_plic_set_irq(void *opaque, int irq, int level)
{
    PlicState *plic = opaque;
    assert(irq > 0 && irq < PLIC_SOURCE_COUNT);
    uint32_t bit = UINT32_C(1) << irq;
    if (level) {
        plic->levels |= bit;
        plic->pending |= bit & ~plic->claimed;
    } else {
        plic->levels &= ~bit;
    }
    plic_update(plic);
}

typedef struct PlicRegister {
    enum { PLIC_INVALID, PLIC_PRIORITY, PLIC_PENDING, PLIC_ENABLE,
           PLIC_THRESHOLD, PLIC_CLAIM } kind;
    unsigned index;
} PlicRegister;

static PlicRegister plic_register(uint64_t offset)
{
    if (offset < PLIC_SOURCE_COUNT * 4) {
        return (PlicRegister){ PLIC_PRIORITY, offset / 4 };
    }
    if (offset == 0x1000) {
        return (PlicRegister){ PLIC_PENDING, 0 };
    }
    uint64_t enable = offset - 0x2000;
    if (enable < PLIC_CONTEXT_COUNT * 0x80 && enable % 0x80 == 0) {
        return (PlicRegister){ PLIC_ENABLE, enable / 0x80 };
    }
    uint64_t control = offset - 0x200000;
    if (control < PLIC_CONTEXT_COUNT * 0x1000) {
        unsigned context = control / 0x1000;
        switch (control % 0x1000) {
        case 0: return (PlicRegister){ PLIC_THRESHOLD, context };
        case 4: return (PlicRegister){ PLIC_CLAIM, context };
        }
    }
    return (PlicRegister){ PLIC_INVALID, 0 };
}

static bool plic_accepts(void *opaque, uint64_t offset, unsigned size, bool write, uint64_t value)
{
    PlicRegister reg = plic_register(offset);
    return reg.kind != PLIC_INVALID && (!write || reg.kind != PLIC_PENDING);
}

static IoResult plic_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    PlicState *plic = opaque;
    PlicRegister reg = plic_register(offset);
    unsigned index = reg.index;
    switch (reg.kind) {
    case PLIC_PRIORITY: *value = plic->priority[index]; break;
    case PLIC_PENDING: *value = plic->pending; break;
    case PLIC_ENABLE: *value = plic->enable[index]; break;
    case PLIC_THRESHOLD: *value = plic->threshold[index]; break;
    case PLIC_CLAIM: {
        /* Threshold gates notification. A polling claim sees all enabled sources. */
        unsigned irq = plic_best_irq(plic, index, 0);
        *value = irq;
        if (irq) {
            uint32_t bit = UINT32_C(1) << irq;
            plic->pending &= ~bit;
            plic->claimed |= bit;
            plic_update(plic);
        }
        break;
    }
    default: g_assert_not_reached();
    }
    return IO_OK;
}

static IoResult plic_write(void *opaque, uint64_t offset, uint64_t value, unsigned size)
{
    PlicState *plic = opaque;
    PlicRegister reg = plic_register(offset);
    unsigned index = reg.index;
    switch (reg.kind) {
    case PLIC_PRIORITY:
        if (index) {
            plic->priority[index] = value & PLIC_MAX_PRIORITY;
        }
        break;
    case PLIC_ENABLE: plic->enable[index] = value & ~UINT32_C(1); break;
    case PLIC_THRESHOLD: plic->threshold[index] = value & PLIC_MAX_PRIORITY; break;
    case PLIC_CLAIM:
        if (value < PLIC_SOURCE_COUNT) {
            uint32_t bit = UINT32_C(1) << value;
            if (plic->claimed & plic->enable[index] & bit) {
                plic->claimed &= ~bit;
                plic->pending |= plic->levels & bit;
            }
        }
        break;
    default: g_assert_not_reached();
    }
    plic_update(plic);
    return IO_OK;
}

static int plic_checkpoint(void *opaque, FILE *stream, bool save)
{
    PlicState *plic = opaque;
    CKPT_ARRAY(plic->priority);
    CKPT_FIELD(plic->pending);
    CKPT_FIELD(plic->claimed);
    CKPT_FIELD(plic->levels);
    CKPT_ARRAY(plic->enable);
    CKPT_ARRAY(plic->threshold);
    if (!save) {
        uint32_t sources = plic->pending | plic->claimed | plic->levels;
        if ((sources & 1) || (plic->pending & plic->claimed) || plic->priority[0]) {
            return -EINVAL;
        }
    }
    return 0;
}

static void plic_post_load(void *opaque)
{
    plic_update(opaque);
}

static void plic_reset(void *opaque)
{
    PlicState *s = opaque;
    *s = (PlicState){ .output = {s->output[0], s->output[1]} };
}

const DeviceClass riscv_plic_io_ops = {
    .access = {
        .read = plic_read,
        .write = plic_write,
        .widths = IO_WIDTH_4,
        .accepts = plic_accepts,
    },
    .fini = free,
    .checkpoint_policy = IO_CHECKPOINT_SAVED,
    .reset = plic_reset, .reset_exit = plic_post_load,
    .checkpoint_id = "riscv-plic",
    .checkpoint = plic_checkpoint,
    .post_load = plic_post_load,
};

PlicState *riscv_plic_init(IRQState machine, IRQState supervisor)
{
    PlicState *plic = calloc(1, sizeof(*plic));
    if (plic) {
        plic->output[0] = machine;
        plic->output[1] = supervisor;
    }
    return plic;
}
