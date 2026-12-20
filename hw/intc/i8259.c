/* 8259 interrupt request, masking, priority and acknowledgement. */
#include "hw/intc/i8259.h"
#include "migration/stream.h"

void i8259_init(I8259State* pic, IRQState output) {
    pic->output = output;
}

static unsigned highest_priority(unsigned requests) {
    return requests & -requests;
}

static unsigned pic_pending(const I8259State* pic) {
    unsigned bit = highest_priority(pic->irr & ~pic->mask);
    return !pic->isr || bit < highest_priority(pic->isr) ? bit : 0;
}

bool i8259_can_raise(const I8259State* pic, unsigned irq) {
    unsigned bit = 1U << irq;
    return !(pic->mask & bit) && (!pic->isr || bit < highest_priority(pic->isr));
}

static void pic_update(I8259State* pic) {
    if (pic->output.handler) {
        qemu_set_irq(&pic->output, pic_pending(pic) != 0);
    }
}

void i8259_set_irq(void* opaque, int irq, int level) {
    I8259State* pic = opaque;
    uint8_t bit = 1U << irq;
    if (level) {
        pic->irr |= bit & ~pic->irq_levels;
        pic->irq_levels |= bit;
    } else {
        pic->irq_levels &= ~bit;
    }
    pic_update(pic);
}

static void pic_write(I8259State* p, bool data, uint8_t value) {
    if (!data) {
        if (value & 0x10) {
            *p = (I8259State){
                .output = p->output,
                .irq_levels = p->irq_levels,
                .init = 1,
                .expect_icw4 = (value & 1) != 0,
            };
        } else if (value & 8) {
            if (value & 2) {
                p->read_isr = value & 1;
            }
        } else if (value & 0x20) {
            if (value & 0x40) {
                p->isr &= ~(1 << (value & 7));
            } else {
                p->isr &= p->isr - 1;
            }
        }
        return;
    }
    switch (p->init) {
    case 1:
        p->base = value & 0xf8;
        p->init++;
        break;
    case 2:
        p->init = p->expect_icw4 ? 3 : 0;
        break;
    case 3:
        p->auto_eoi = value & 2;
        p->init = 0;
        break;
    default:
        p->mask = value;
        break;
    }
}

static IoResult pic_io_read(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    const I8259State* pic = opaque;
    *value = offset ? pic->mask : (pic->read_isr ? pic->isr : pic->irr);
    return IO_OK;
}

static IoResult pic_io_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    I8259State* pic = opaque;
    pic_write(pic, offset, value);
    pic_update(pic);
    return IO_OK;
}

int i8259_acknowledge(void* opaque) {
    I8259State* pic = opaque;
    unsigned bit = pic_pending(pic);
    if (!bit) {
        return -1;
    }
    pic->irr &= ~bit;
    if (!pic->auto_eoi) {
        pic->isr |= bit;
    }
    pic_update(pic);
    return pic->base + __builtin_ctz(bit);
}

static int pic_checkpoint(void* opaque, FILE* stream, bool save) {
    I8259State* pic = opaque;
    CKPT_FIELD(pic->base);
    CKPT_FIELD(pic->mask);
    CKPT_FIELD(pic->irr);
    CKPT_FIELD(pic->isr);
    CKPT_FIELD(pic->init);
    CKPT_FIELD(pic->expect_icw4);
    CKPT_FIELD(pic->read_isr);
    CKPT_FIELD(pic->auto_eoi);
    CKPT_FIELD(pic->irq_levels);
    return 0;
}

static void pic_post_load(void* opaque) {
    I8259State* pic = opaque;
    pic_update(pic);
}

static void pic_reset(void* opaque) {
    I8259State* pic = opaque;
    *pic = (I8259State){.output = pic->output, .mask = 0xff};
}

const DeviceClass i8259_io_ops = {
    .access = {
        .read = pic_io_read,
        .write = pic_io_write,
        .widths = IO_WIDTH_1,
    },
    .checkpoint_policy = IO_CHECKPOINT_SAVED,
    .reset = pic_reset,
    .reset_exit = pic_post_load,
    .checkpoint_id = "i8259",
    .checkpoint = pic_checkpoint,
    .post_load = pic_post_load,
};
