#include "qemu/osdep.h"
#include "hw/char/pl011.h"
#include "migration/checkpoint.h"
#include "qemu/fifo8.h"

enum {
    PL011_FIFO_SIZE = 16,
    PL011_DR = 0x00,
    PL011_RSR = 0x04,
    PL011_FR = 0x18,
    PL011_LCRH = 0x2c,
    PL011_CR = 0x30,
    PL011_IFLS = 0x34,
    PL011_IMSC = 0x38,
    PL011_RIS = 0x3c,
    PL011_MIS = 0x40,
    PL011_ICR = 0x44,
    PL011_DMACR = 0x48,
    PL011_FR_RXFE = 1 << 4,
    PL011_FR_RXFF = 1 << 6,
    PL011_FR_TXFE = 1 << 7,
    PL011_FEN = 1 << 4,
    PL011_UARTEN = 1 << 0,
    PL011_TXE = 1 << 8,
    PL011_RXE = 1 << 9,
    PL011_INT_RX = 1 << 4,
    PL011_INT_TX = 1 << 5,
};

struct PL011State {
    uint32_t regs[PL011_DMACR / 4 + 1], pending;
    Fifo8 rx;
    IRQState irq;
    CharBackend backend;
};

/* Implemented fields from ARM DDI 0183F, PrimeCell UART (PL011) TRM,
 * Table 3-1. Arm BSA DEN0094C B.2 requires each access to start at the
 * register base address. Reserved entries read as zero and ignore writes. */
static const uint32_t pl011_masks[PL011_DMACR / 4 + 1] = {
    [PL011_RSR / 4] = 0xf,   /* UARTRSR/UARTECR */
    [0x18 / 4] = 0x1ff,      /* UARTFR */
    [0x20 / 4] = 0xff,       /* UARTILPR */
    [0x24 / 4] = 0xffff,     /* UARTIBRD */
    [0x28 / 4] = 0x3f,       /* UARTFBRD */
    [0x2c / 4] = 0xff,       /* UARTLCR_H */
    [PL011_CR / 4] = 0xff87, /* Table 3-12: UARTCR[6:3] reads as zero. */
    [PL011_IFLS / 4] = 0x3f,
    [0x38 / 4] = 0x7ff, /* UARTIMSC */
    [0x3c / 4] = 0x7ff, /* UARTRIS */
    [0x40 / 4] = 0x7ff, /* UARTMIS */
    [0x44 / 4] = 0x7ff, /* UARTICR */
    [0x48 / 4] = 0x7,   /* UARTDMACR */
};

static uint32_t pl011_size_mask(unsigned size) {
    return size >= 4 ? UINT32_MAX : (1u << (size * 8)) - 1;
}

static uint32_t pl011_merge(uint32_t old, uint64_t value, unsigned size) {
    uint32_t mask = pl011_size_mask(size);
    return (old & ~mask) | ((uint32_t)value & mask);
}

static bool pl011_accepts(void* opaque, uint64_t off, unsigned size,
                          bool write, uint64_t value) {
    return !(off & 3);
}

static unsigned pl011_fifo_depth(const PL011State* s) {
    return s->regs[PL011_LCRH / 4] & PL011_FEN ? PL011_FIFO_SIZE : 1;
}

static size_t pl011_rx_capacity(void* opaque) {
    const PL011State* s = opaque;
    unsigned enabled = PL011_UARTEN | PL011_RXE;
    if ((s->regs[PL011_CR / 4] & enabled) != enabled) {
        return 0;
    }
    return pl011_fifo_depth(s) - s->rx.num;
}

static void pl011_update_irq(PL011State* s) {
    qemu_set_irq(&s->irq, !!(s->pending & s->regs[PL011_IMSC / 4]));
}

static void pl011_console_rx(void* opaque, const uint8_t* data, size_t count) {
    PL011State* s = opaque;
    fifo8_push_all(&s->rx, data, count);
    s->pending |= PL011_INT_RX;
    pl011_update_irq(s);
}

static IoResult pl011_write(void* opaque, uint64_t off, uint64_t value,
                            unsigned size) {
    PL011State* s = opaque;
    unsigned index = off >> 2;
    switch (off) {
    case PL011_DR:
        /* Like QEMU, allow early console output before guests set UARTEN. */
        char_write_byte(s->backend, value);
        s->pending |= PL011_INT_TX;
        break;
    case PL011_RSR:
        s->regs[index] = 0; /* A write to UARTECR clears the error status. */
        break;
    case PL011_ICR:
        s->pending &= ~(value & pl011_masks[index]);
        break;
    case PL011_LCRH: {
        uint32_t old = s->regs[index];
        uint32_t next = pl011_merge(old, value, size) & pl011_masks[index];
        if ((old ^ next) & PL011_FEN) {
            fifo8_reset(&s->rx);
            s->pending &= ~PL011_INT_RX;
        }
        s->regs[index] = next;
        break;
    }
    case PL011_FR:
    case PL011_RIS:
    case PL011_MIS:
        break;
    default:
        if (off < sizeof(s->regs)) {
            s->regs[index] = pl011_merge(s->regs[index], value, size) &
                             pl011_masks[index];
        }
        break;
    }
    pl011_update_irq(s);
    return IO_OK;
}

static IoResult pl011_read(void* opaque, uint64_t off, unsigned size,
                           uint64_t* value) {
    PL011State* s = opaque;
    static const uint8_t id[] = {0x11, 0x10, 0x14, 0, 0x0d, 0xf0, 5, 0xb1};
    uint32_t size_mask = pl011_size_mask(size);
    if (off >= 0xfe0 && off < 0x1000) {
        *value = id[(off - 0xfe0) >> 2] & size_mask;
        return IO_OK;
    }
    switch (off) {
    case PL011_DR:
        *value = (fifo8_is_empty(&s->rx) ? 0 : fifo8_pop(&s->rx)) & size_mask;
        if (fifo8_is_empty(&s->rx)) {
            s->pending &= ~PL011_INT_RX;
            pl011_update_irq(s);
        }
        break;
    case PL011_FR:
        *value = (PL011_FR_TXFE |
                  (fifo8_is_empty(&s->rx) ? PL011_FR_RXFE : 0) |
                  (s->rx.num == pl011_fifo_depth(s) ? PL011_FR_RXFF : 0)) &
                 size_mask;
        break;
    case PL011_RIS:
        *value = s->pending & size_mask;
        break;
    case PL011_MIS:
        *value = (s->pending & s->regs[PL011_IMSC / 4]) & size_mask;
        break;
    default:
        *value = off < sizeof(s->regs)
                     ? (s->regs[off >> 2] & pl011_masks[off >> 2] & size_mask)
                     : 0;
        break;
    }
    return IO_OK;
}

static void pl011_destroy(void* opaque) {
    PL011State* s = opaque;
    fifo8_destroy(&s->rx);
    free(s);
}

static int pl011_checkpoint(void* opaque, FILE* stream, bool save);

static void pl011_post_load(void* opaque) {
    pl011_update_irq(opaque);
}

static void pl011_reset(void* opaque) {
    PL011State* s = opaque;
    memset(s->regs, 0, sizeof(s->regs));
    /* ARM DDI 0183F Table 3-1 resets UARTEN low, TXE and RXE high,
     * and both FIFO interrupt thresholds to half full. */
    s->regs[PL011_CR / 4] = PL011_TXE | PL011_RXE;
    s->regs[PL011_IFLS / 4] = 0x12;
    s->pending = 0;
    fifo8_reset(&s->rx);
}

static const DeviceClass pl011_io_ops = {
    .access = {
        .read = pl011_read,
        .write = pl011_write,
        .widths = IO_WIDTH_1 | IO_WIDTH_2 | IO_WIDTH_4,
        .accepts = pl011_accepts,
    },
    .fini = pl011_destroy,
    .console_rx_capacity = pl011_rx_capacity,
    .console_rx = pl011_console_rx,
    .checkpoint_policy = IO_CHECKPOINT_SAVED,
    .reset = pl011_reset,
    .reset_exit = pl011_post_load,
    .checkpoint_id = "pl011",
    .checkpoint = pl011_checkpoint,
    .post_load = pl011_post_load,
};

DeviceState* pl011_register(IoBus* bus, IoSpace space, IoResource regs, CharBackend backend) {
    PL011State* s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->backend = backend;
    fifo8_create(&s->rx, PL011_FIFO_SIZE);
    return io_register_irq_device(bus, space, regs, s, &pl011_io_ops, &s->irq);
}

static int pl011_checkpoint(void* opaque, FILE* stream, bool save) {
    PL011State* s = opaque;
    CKPT_ARRAY(s->regs);
    CKPT_FIELD(s->pending);
    return checkpoint_uart_rx(stream, save, &s->rx, pl011_fifo_depth(s));
}
