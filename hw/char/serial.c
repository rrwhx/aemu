/*
 * QEMU 16550A UART emulation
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
#include "hw/char/serial.h"
#include "hw/char/console.h"
#include "hw/core/irq.h"
#include "hw/core/machine.h"
#include "hw/core/timer.h"
#include "exec/exec-events.h"
#include "qemu/fifo8.h"
#include "migration/stream.h"

#define UART_FIFO_LENGTH 16 /* 16550A FIFO length */

#define UART_LCR_DLAB 0x80 /* Divisor latch access bit */

#define UART_IER_MSI  0x08 /* Enable Modem status interrupt */
#define UART_IER_RLSI 0x04 /* Enable receiver line status interrupt */
#define UART_IER_THRI 0x02 /* Enable Transmitter holding register int. */
#define UART_IER_RDI  0x01 /* Enable receiver data interrupt */

#define UART_IIR_NO_INT 0x01 /* No interrupts pending */
#define UART_IIR_ID     0x06 /* Mask for the interrupt ID */

#define UART_IIR_MSI  0x00 /* Modem status interrupt */
#define UART_IIR_THRI 0x02 /* Transmitter holding register empty */
#define UART_IIR_RDI  0x04 /* Receiver data interrupt */
#define UART_IIR_RLSI 0x06 /* Receiver line status interrupt */
#define UART_IIR_CTI  0x0C /* Character Timeout Indication */

#define UART_IIR_FENF 0x80 /* Fifo enabled, but not functionning */
#define UART_IIR_FE   0xC0 /* Fifo enabled */

/*
 * These are the definitions for the Modem Control Register
 */
#define UART_MCR_LOOP 0x10 /* Enable loopback test mode */
#define UART_MCR_OUT2 0x08 /* Out2 complement */
#define UART_MCR_OUT1 0x04 /* Out1 complement */
#define UART_MCR_RTS  0x02 /* RTS complement */
#define UART_MCR_DTR  0x01 /* DTR complement */

/*
 * These are the definitions for the Modem Status Register
 */
#define UART_MSR_DCD       0x80 /* Data Carrier Detect */
#define UART_MSR_RI        0x40 /* Ring Indicator */
#define UART_MSR_DSR       0x20 /* Data Set Ready */
#define UART_MSR_CTS       0x10 /* Clear to Send */
#define UART_MSR_DDCD      0x08 /* Delta DCD */
#define UART_MSR_TERI      0x04 /* Trailing edge ring indicator */
#define UART_MSR_DDSR      0x02 /* Delta DSR */
#define UART_MSR_DCTS      0x01 /* Delta CTS */
#define UART_MSR_ANY_DELTA 0x0F /* Any of the delta bits! */

#define UART_LSR_TEMT    0x40 /* Transmitter empty */
#define UART_LSR_THRE    0x20 /* Transmit-hold-register empty */
#define UART_LSR_BI      0x10 /* Break interrupt indicator */
#define UART_LSR_FE      0x08 /* Frame error indicator */
#define UART_LSR_PE      0x04 /* Parity error indicator */
#define UART_LSR_OE      0x02 /* Overrun error indicator */
#define UART_LSR_DR      0x01 /* Receiver data ready */
#define UART_LSR_INT_ANY 0x1E /* Any of the lsr-interrupt-triggering status bits */

/* Interrupt trigger levels. The byte-counts are for 16550A - in newer UARTs the byte-count for each ITL is higher. */

#define UART_FCR_ITL_1 0x00 /* 1 byte ITL */
#define UART_FCR_ITL_2 0x40 /* 4 bytes ITL */
#define UART_FCR_ITL_3 0x80 /* 8 bytes ITL */
#define UART_FCR_ITL_4 0xC0 /* 14 bytes ITL */

#define UART_FCR_DMS 0x08 /* DMA Mode Select */
#define UART_FCR_XFR 0x04 /* XMIT Fifo Reset */
#define UART_FCR_RFR 0x02 /* RCVR Fifo Reset */
#define UART_FCR_FE  0x01 /* FIFO Enable */
#define UART_FCR_MASK (UART_FCR_ITL_4 | UART_FCR_DMS | UART_FCR_FE)

typedef struct SerialState {
    CharBackend backend;
    uint16_t divider;
    uint8_t rbr; /* receive register */
    uint8_t thr; /* transmit holding register */
    uint8_t tsr; /* transmit shift register */
    uint8_t ier;
    uint8_t iir; /* read only */
    uint8_t lcr;
    uint8_t mcr;
    uint8_t lsr; /* read only */
    uint8_t msr; /* read only */
    uint8_t scr;
    uint8_t fcr;
    /* Hidden state needed for TX IRQ generation because reading IIR can
     * clear it. */
    int thr_ipending;
    Fifo8 recv_fifo;
    Fifo8 xmit_fifo;
    uint8_t recv_fifo_itl; /* Interrupt trigger level for recv_fifo. */
    int timeout_ipending; /* Timeout interrupt pending state. */
    IRQState irq;
    bool gate_out2; /* ISA boards gate the IRQ pin through MCR.OUT2. */
    uint32_t input_hz;
    uint64_t timeout_remaining; /* Restored delay before post_load arms it. */
    GuestTimer fifo_timeout_timer;
} SerialState;

static void serial_receive1(void *opaque, const uint8_t *buf, int size);
static void serial_xmit(SerialState *s);

static inline void recv_fifo_put(SerialState *s, uint8_t chr)
{
    /* Receive overruns do not overwrite FIFO contents. */
    if (!fifo8_is_full(&s->recv_fifo)) {
        fifo8_push(&s->recv_fifo, chr);
    } else {
        s->lsr |= UART_LSR_OE;
    }
}

static void serial_update_irq(SerialState *s)
{
    uint8_t tmp_iir = UART_IIR_NO_INT;

    if ((s->ier & UART_IER_RLSI) && (s->lsr & UART_LSR_INT_ANY)) {
        tmp_iir = UART_IIR_RLSI;
    } else if ((s->ier & UART_IER_RDI) && s->timeout_ipending) {
        /* Note that(s->ier & UART_IER_RDI) can mask this interrupt,
         * this is not in the specification but is observed on existing
         * hardware.  */
        tmp_iir = UART_IIR_CTI;
    } else if ((s->ier & UART_IER_RDI) && (s->lsr & UART_LSR_DR) &&
               (!(s->fcr & UART_FCR_FE) || s->recv_fifo.num >= s->recv_fifo_itl)) {
        tmp_iir = UART_IIR_RDI;
    } else if ((s->ier & UART_IER_THRI) && s->thr_ipending) {
        tmp_iir = UART_IIR_THRI;
    } else if ((s->ier & UART_IER_MSI) && (s->msr & UART_MSR_ANY_DELTA)) {
        tmp_iir = UART_IIR_MSI;
    }

    s->iir = tmp_iir | (s->iir & 0xF0);

    bool enabled = !s->gate_out2 || (s->mcr & UART_MCR_OUT2);
    qemu_set_irq(&s->irq, enabled && tmp_iir != UART_IIR_NO_INT);
}

static void serial_update_msl(SerialState *s)
{
    /* AEMU has no host modem-control backend. Like QEMU's GET_TIOCM
     * ENOTSUP path, retain the reset line status and delta bits. */
    (void)s;
}

static uint64_t serial_timeout_ticks(const SerialState *s)
{
    unsigned data_bits = (s->lcr & 3) + 5;
    unsigned stop_bits = (s->lcr & 4) ? 2 : 1;
    unsigned frame_size = 1 + data_bits + stop_bits + ((s->lcr & 8) ? 1 : 0);
    /* PC16550D uses 16 input clocks per divisor per bit. Round the entire
     * four-character timeout up once, in guest ticks. QEMU uses 3500 baud
     * for a zero divisor. */
    uint64_t ticks = 4ULL * frame_size * s->fifo_timeout_timer.machine->clock.frequency;
    return s->divider ? DIV_ROUND_UP(ticks * 16 * s->divider, s->input_hz)
                      : DIV_ROUND_UP(ticks, 3500);
}

static void serial_timeout_arm(SerialState *s)
{
    GuestTimer *timer = &s->fifo_timeout_timer;
    if (timer->machine) {
        guest_timer_mod(timer, exec_icount_after(machine_clock_read(timer->machine),
                                                 serial_timeout_ticks(s)));
    }
}

static void serial_timeout_del(SerialState *s)
{
    guest_timer_del(&s->fifo_timeout_timer);
}

static uint64_t serial_timeout_idle_deadline(void *opaque, uint64_t now)
{
    SerialState *s = opaque;
    (void)now;
    return (s->ier & UART_IER_RDI) ? guest_timer_expire(&s->fifo_timeout_timer)
                                   : UINT64_MAX;
}

static void serial_xmit(SerialState *s)
{
    do {
        assert(!(s->lsr & UART_LSR_TEMT));
        assert(!(s->lsr & UART_LSR_THRE));

        if (s->fcr & UART_FCR_FE) {
            assert(!fifo8_is_empty(&s->xmit_fifo));
            s->tsr = fifo8_pop(&s->xmit_fifo);
            if (!s->xmit_fifo.num) {
                s->lsr |= UART_LSR_THRE;
            }
        } else {
            s->tsr = s->thr;
            s->lsr |= UART_LSR_THRE;
        }
        if ((s->lsr & UART_LSR_THRE) && !s->thr_ipending) {
            s->thr_ipending = 1;
            serial_update_irq(s);
        }

        if (s->mcr & UART_MCR_LOOP) {
            /* in loopback mode, say that we just received a char */
            serial_receive1(s, &s->tsr, 1);
        } else {
            char_write_byte(s->backend, s->tsr);
        }

        /* Transmit another byte if it is already available. It is only
           possible when FIFO is enabled and not empty. */
    } while (!(s->lsr & UART_LSR_THRE));

    s->lsr |= UART_LSR_TEMT;
}

/* Set the FCR and its derived state without clearing FIFOs or raising IRQs. */
static void serial_write_fcr(SerialState *s, uint8_t val)
{
    /* Set fcr - val only has the bits that are supposed to "stick" */
    s->fcr = val;

    if (val & UART_FCR_FE) {
        s->iir |= UART_IIR_FE;
        /* Set recv_fifo trigger Level */
        switch (val & 0xC0) {
        case UART_FCR_ITL_1:
            s->recv_fifo_itl = 1;
            break;
        case UART_FCR_ITL_2:
            s->recv_fifo_itl = 4;
            break;
        case UART_FCR_ITL_3:
            s->recv_fifo_itl = 8;
            break;
        case UART_FCR_ITL_4:
            s->recv_fifo_itl = 14;
            break;
        }
    } else {
        s->iir &= ~UART_IIR_FE;
    }
}

static IoResult serial_ioport_write(void *opaque, uint64_t addr, uint64_t val, unsigned size)
{
    SerialState *s = (SerialState *)opaque;

    addr &= 7;
    switch (addr) {
    default:
    case 0:
        if (s->lcr & UART_LCR_DLAB) {
            s->divider = (s->divider & 0xff00) | val;
        } else {
            s->thr = (uint8_t)val;
            if (s->fcr & UART_FCR_FE) {
                /* xmit overruns overwrite data, so make space if needed */
                if (fifo8_is_full(&s->xmit_fifo)) {
                    fifo8_pop(&s->xmit_fifo);
                }
                fifo8_push(&s->xmit_fifo, s->thr);
            }
            s->thr_ipending = 0;
            s->lsr &= ~UART_LSR_THRE;
            s->lsr &= ~UART_LSR_TEMT;
            serial_update_irq(s);
            serial_xmit(s);
        }
        break;
    case 1:
        if (s->lcr & UART_LCR_DLAB) {
            s->divider = (s->divider & 0x00ff) | (val << 8);
        } else {
            uint8_t changed = (s->ier ^ val) & 0x0f;
            s->ier = val & 0x0f;
            if ((changed & UART_IER_MSI) && (s->ier & UART_IER_MSI)) {
                serial_update_msl(s);
            }

            /* Turning on the THRE interrupt on IER can trigger the interrupt
             * if LSR.THRE=1, even if it had been masked before by reading IIR.
             * This is not in the datasheet, but Windows relies on it.  It is
             * unclear if THRE has to be resampled every time THRI becomes
             * 1, or only on the rising edge.  Bochs does the latter, and Windows
             * always toggles IER to all zeroes and back to all ones, so do the
             * same.
             *
             */
            if (changed & UART_IER_THRI) {
                if ((s->ier & UART_IER_THRI) && (s->lsr & UART_LSR_THRE)) {
                    s->thr_ipending = 1;
                } else {
                    s->thr_ipending = 0;
                }
            }

            if (changed) {
                serial_update_irq(s);
            }
        }
        break;
    case 2:
        /* Did the enable/disable flag change? If so, make sure FIFOs get flushed */
        if ((val ^ s->fcr) & UART_FCR_FE) {
            val |= UART_FCR_XFR | UART_FCR_RFR;
        }

        /* FIFO clear */

        if (val & UART_FCR_RFR) {
            s->lsr &= ~(UART_LSR_DR | UART_LSR_BI);
            serial_timeout_del(s);
            s->timeout_remaining = 0;
            s->timeout_ipending = 0;
            fifo8_reset(&s->recv_fifo);
        }

        if (val & UART_FCR_XFR) {
            s->lsr |= UART_LSR_THRE;
            s->thr_ipending = 1;
            fifo8_reset(&s->xmit_fifo);
        }

        serial_write_fcr(s, val & UART_FCR_MASK);
        serial_update_irq(s);
        break;
    case 3:
        s->lcr = val;
        break;
    case 4: {
        uint8_t old_mcr = s->mcr;
        s->mcr = val & 0x1f;
        if ((old_mcr ^ s->mcr) & UART_MCR_OUT2) {
            serial_update_irq(s);
        }
        break;
    }
    case 5:
        break;
    case 6:
        break;
    case 7:
        s->scr = val;
        break;
    }
    return IO_OK;
}

static IoResult serial_ioport_read(void *opaque, uint64_t addr, unsigned size, uint64_t *value)
{
    SerialState *s = (SerialState *)opaque;
    uint32_t ret;

    addr &= 7;
    switch (addr) {
    default:
    case 0:
        if (s->lcr & UART_LCR_DLAB) {
            ret = s->divider & 0xff;
        } else {
            if (s->fcr & UART_FCR_FE) {
                ret = fifo8_is_empty(&s->recv_fifo) ? 0 : fifo8_pop(&s->recv_fifo);
                if (fifo8_is_empty(&s->recv_fifo)) {
                    s->lsr &= ~(UART_LSR_DR | UART_LSR_BI);
                    serial_timeout_del(s);
                } else {
                    serial_timeout_arm(s);
                }
                s->timeout_ipending = 0;
            } else {
                ret = s->rbr;
                s->lsr &= ~(UART_LSR_DR | UART_LSR_BI);
            }
            serial_update_irq(s);
        }
        break;
    case 1:
        if (s->lcr & UART_LCR_DLAB) {
            ret = (s->divider >> 8) & 0xff;
        } else {
            ret = s->ier;
        }
        break;
    case 2:
        ret = s->iir;
        if ((ret & UART_IIR_ID) == UART_IIR_THRI) {
            s->thr_ipending = 0;
            serial_update_irq(s);
        }
        break;
    case 3:
        ret = s->lcr;
        break;
    case 4:
        ret = s->mcr;
        break;
    case 5:
        ret = s->lsr;
        /* Clear break and overrun interrupts */
        if (s->lsr & (UART_LSR_BI | UART_LSR_OE)) {
            s->lsr &= ~(UART_LSR_BI | UART_LSR_OE);
            serial_update_irq(s);
        }
        break;
    case 6:
        if (s->mcr & UART_MCR_LOOP) {
            /* in loopback, the modem output pins are connected to the
               inputs */
            ret = (s->mcr & 0x0c) << 4;
            ret |= (s->mcr & 0x02) << 3;
            ret |= (s->mcr & 0x01) << 5;
        } else {
            serial_update_msl(s);
            ret = s->msr;
            /* Clear delta bits & msr int after read, if they were set */
            if (s->msr & UART_MSR_ANY_DELTA) {
                s->msr &= 0xF0;
                serial_update_irq(s);
            }
        }
        break;
    case 7:
        ret = s->scr;
        break;
    }
    *value = ret;
    return IO_OK;
}

static void fifo_timeout_int(void *opaque, uint64_t now)
{
    SerialState *s = (SerialState *)opaque;
    (void)now;
    if (!fifo8_is_empty(&s->recv_fifo)) {
        s->timeout_ipending = 1;
        serial_update_irq(s);
    }
}

static void serial_receive1(void *opaque, const uint8_t *buf, int size)
{
    SerialState *s = (SerialState *)opaque;

    if (s->fcr & UART_FCR_FE) {
        int i;
        for (i = 0; i < size; i++) {
            recv_fifo_put(s, buf[i]);
        }
        s->lsr |= UART_LSR_DR;
        serial_timeout_arm(s);
    } else {
        if (s->lsr & UART_LSR_DR)
            s->lsr |= UART_LSR_OE;
        s->rbr = buf[0];
        s->lsr |= UART_LSR_DR;
    }
    serial_update_irq(s);
}

static void serial_reset(void *opaque)
{
    SerialState *s = (SerialState *)opaque;

    s->rbr = 0;
    s->ier = 0;
    s->fcr = 0;
    s->recv_fifo_itl = 1;
    s->iir = UART_IIR_NO_INT;
    s->lcr = 0;
    s->lsr = UART_LSR_TEMT | UART_LSR_THRE;
    s->msr = UART_MSR_DCD | UART_MSR_DSR | UART_MSR_CTS;
    /* Default to 9600 baud, 1 start bit, 8 data bits, 1 stop bit, no parity. */
    s->divider = 0x0C;
    s->mcr = UART_MCR_OUT2;
    s->scr = 0;
    s->timeout_ipending = 0;
    s->timeout_remaining = 0;
    guest_timer_del(&s->fifo_timeout_timer);

    fifo8_reset(&s->recv_fifo);
    fifo8_reset(&s->xmit_fifo);

    s->thr_ipending = 0;

    serial_update_msl(s);
    s->msr &= ~UART_MSR_ANY_DELTA;
}

static size_t serial_rx_capacity(void *opaque)
{
    SerialState *s = opaque;
    if (s->mcr & UART_MCR_LOOP) {
        return 0;
    }
    return s->fcr & UART_FCR_FE ? fifo8_num_free(&s->recv_fifo) : !(s->lsr & UART_LSR_DR);
}

static void serial_destroy(void *opaque)
{
    SerialState *s = opaque;
    guest_timer_deinit(&s->fifo_timeout_timer);
    fifo8_destroy(&s->recv_fifo);
    fifo8_destroy(&s->xmit_fifo);
    free(s);
}

static void serial_console_rx(void *opaque, const uint8_t *data, size_t count)
{
    SerialState *s = opaque;
    serial_receive1(s, data, count);
}

/* The TX FIFO drains synchronously in the THR write handler. */
typedef struct SerialCheckpoint {
    uint8_t divider_lo, divider_hi;
    uint8_t rbr, thr, tsr, ier, lcr, mcr, lsr, msr, scr, fcr;
    uint8_t thr_pending, timeout_pending;
} SerialCheckpoint;

_Static_assert(sizeof(SerialCheckpoint) == 14, "16550 checkpoint layout");

static int serial_checkpoint(void *opaque, FILE *stream, bool save)
{
    SerialState *s = opaque;
    SerialCheckpoint state = {
        .divider_lo = s->divider & 0xff,
        .divider_hi = s->divider >> 8,
        .rbr = s->rbr,
        .thr = s->thr,
        .tsr = s->tsr,
        .ier = s->ier,
        .lcr = s->lcr,
        .mcr = s->mcr,
        .lsr = s->lsr,
        .msr = s->msr,
        .scr = s->scr,
        .fcr = s->fcr,
        .thr_pending = s->thr_ipending,
        .timeout_pending = s->timeout_ipending,
    };

    int status = checkpoint_bytes(stream, save, &state, sizeof(state));
    if (status) {
        return status;
    }
    bool fifo_enabled = state.fcr & UART_FCR_FE;
    status = checkpoint_uart_rx(stream, save, &s->recv_fifo, fifo_enabled ? UART_FIFO_LENGTH : 0);
    if (status) {
        return status;
    }
    uint64_t timeout_remaining = 0;
    if (save && guest_timer_pending(&s->fifo_timeout_timer)) {
        uint64_t now = machine_clock_read(s->fifo_timeout_timer.machine);
        uint64_t expire = guest_timer_expire(&s->fifo_timeout_timer);
        timeout_remaining = expire > now ? expire - now : 1;
    }
    status = checkpoint_u64(stream, save, &timeout_remaining);
    if (status || save) {
        return status;
    }
    bool data_ready = state.lsr & UART_LSR_DR;
    bool rx_pending = !fifo8_is_empty(&s->recv_fifo);
    if (state.thr_pending > 1 || state.timeout_pending > 1 ||
        (state.timeout_pending && !rx_pending) || (timeout_remaining && !rx_pending) ||
        (fifo_enabled && data_ready != rx_pending) ||
        (state.ier & ~0x0f) || (state.mcr & ~0x1f) || (state.fcr & ~UART_FCR_MASK)) {
        return -EINVAL;
    }

    serial_timeout_del(s);
    s->divider = state.divider_lo | (state.divider_hi << 8);
    s->rbr = state.rbr;
    s->thr = state.thr;
    s->tsr = state.tsr;
    s->ier = state.ier;
    s->lcr = state.lcr;
    s->mcr = state.mcr;
    s->lsr = state.lsr;
    s->msr = state.msr;
    s->scr = state.scr;
    s->thr_ipending = state.thr_pending;
    s->timeout_ipending = state.timeout_pending;
    s->timeout_remaining = timeout_remaining;
    serial_write_fcr(s, state.fcr);
    return 0;
}

static void serial_post_load(void *opaque)
{
    SerialState *s = opaque;
    if (s->timeout_remaining && s->fifo_timeout_timer.machine) {
        guest_timer_mod(&s->fifo_timeout_timer,
                        exec_icount_after(machine_clock_read(s->fifo_timeout_timer.machine),
                                          s->timeout_remaining));
        s->timeout_remaining = 0;
    }
    serial_update_irq(s);
}

static const DeviceClass serial_io_ops = {
    .access = {
        .read = serial_ioport_read,
        .write = serial_ioport_write,
        .widths = IO_WIDTH_1,
    },
    .fini = serial_destroy,
    .console_rx_capacity = serial_rx_capacity,
    .console_rx = serial_console_rx,
    .checkpoint_policy = IO_CHECKPOINT_SAVED,
    .reset = serial_reset, .reset_exit = serial_post_load,
    .checkpoint_id = "ns16550a",
    .checkpoint = serial_checkpoint,
    .post_load = serial_post_load,
};

DeviceState *serial_register(IoBus *bus, IoSpace space, IoResource resource,
                             CharBackend backend)
{
    if (!resource.clock_hz) {
        errno = EINVAL;
        return NULL;
    }
    SerialState *s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->backend = backend;
    s->input_hz = resource.clock_hz;
    fifo8_create(&s->recv_fifo, UART_FIFO_LENGTH);
    fifo8_create(&s->xmit_fifo, UART_FIFO_LENGTH);
    if (bus->machine &&
        !guest_timer_init(&s->fifo_timeout_timer, bus->machine, "serial.fifo",
                          fifo_timeout_int, s)) {
        fifo8_destroy(&s->recv_fifo);
        fifo8_destroy(&s->xmit_fifo);
        free(s);
        return NULL;
    }
    if (bus->machine) {
        s->fifo_timeout_timer.idle_deadline = serial_timeout_idle_deadline;
    }
    return io_register_irq_device(bus, space, resource, s, &serial_io_ops, &s->irq);
}

void serial_set_gate_out2(DeviceState *device, bool gate_out2)
{
    SerialState *s = device->opaque;
    s->gate_out2 = gate_out2;
    serial_update_irq(s);
}
