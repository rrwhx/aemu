/* GB100 interrupt aggregation, masking and delivery. */
#include "qemu/osdep.h"
#include "qemu/emu-utils.h"
#include "gb100.h"

uint32_t gb100_intr_read(Interrupts* q, unsigned off) {
    unsigned index = (off >> 2) & 127;
    if (off < LEAF_ENABLE) {
        return q->pending[index];
    }
    if (off < TOP) {
        return q->enable[index];
    }
    return off < TOP_ENABLE ? q->top[index & 1] : q->mask[index & 1];
}

/* The virtual board prefers separate messages for GR, UVM, GSP,
 * CE0, CE1 and access counters. A driver using fewer entries shares
 * the subtree's message, then falls back to the default message. */
static unsigned message_index(GB100* s, unsigned vector) {
    if (!pci_msix_enabled(&s->pci)) {
        return 0;
    }
    unsigned subtree = vector / 64, index = subtree;
    switch (vector) {
    case GSP_CE0_STALL_VECTOR:
    case GSP_CE0_NONSTALL_VECTOR:
        index = 3;
        break;
    case GSP_CE1_STALL_VECTOR:
    case GSP_CE1_NONSTALL_VECTOR:
        index = 4;
        break;
    case GSP_ACCESS_VECTOR:
        index = 5;
        break;
    }
    if (index != subtree && pci_msix_configured(&s->pci, index)) {
        return index;
    }
    return pci_msix_configured(&s->pci, subtree) ? subtree : 0;
}

/* Track delivery at the source, not just the top bit. A second source
 * in the same subtree may need to notify a different MSI-X handler. */
static void update_subtree(GB100* s, unsigned subtree) {
    Interrupts* q = &s->intr;
    bool messages = pci_msix_enabled(&s->pci) || pci_msi_enabled(&s->pci);
    unsigned word = subtree / 32;
    uint32_t bit = 1u << (subtree % 32);
    q->top[word] &= ~bit;
    for (unsigned i = subtree * 2; i < subtree * 2 + 2; i++) {
        uint32_t pending = q->pending[i] & q->enable[i];
        if (pending) {
            q->top[word] |= bit;
        }
        uint32_t active = messages && (q->mask[word] & bit) ? pending : 0;
        uint32_t rising = active & ~q->sent[i];
        q->sent[i] = active;
        while (rising) {
            pci_notify(&s->pci, message_index(s, i * 32 + ctz32(rising)));
            rising &= rising - 1;
        }
    }
}

void gb100_intr_write(GB100* s, unsigned off, uint32_t value) {
    Interrupts* q = &s->intr;
    unsigned index = (off >> 2) & 127;
    if (off == TRIGGER) {
        if (value >= 4096) {
            return;
        }
        index = value / 32;
        q->pending[index] |= 1u << (value % 32);
        qemu_log_mask(CPU_LOG_GB100, "gb100 interrupt vector=%u msi=%d msix=%d\n",
                      value, pci_msi_enabled(&s->pci), pci_msix_enabled(&s->pci));
    } else if (off < LEAF_ENABLE) {
        q->pending[index] &= ~value;
        if (!index && (value & ((1u << GSP_CE0_STALL_VECTOR) | (1u << GSP_CE1_STALL_VECTOR)))) {
            for (GspChannel* c = s->gsp.channels; c; c = c->next) {
                if (c->wait_vector && (value & (1u << c->wait_vector))) {
                    c->wait_vector = 0;
                    device_timer_kick(&s->work);
                }
            }
        }
    } else if (off < LEAF_DISABLE) {
        q->enable[index] |= value;
    } else if (off < TOP) {
        q->enable[index] &= ~value;
    } else if (off >= TOP_ENABLE && off < TOP_DISABLE) {
        q->mask[index & 1] |= value;
    } else if (off >= TOP_DISABLE && off < TOP_DISABLE + 8) {
        q->mask[index & 1] &= ~value;
    }
    if (off < TOP || off == TRIGGER) {
        update_subtree(s, index / 2);
    } else {
        while (value) {
            update_subtree(s, (index & 1) * 32 + ctz32(value));
            value &= value - 1;
        }
    }
    bool line = (q->top[0] & q->mask[0]) || (q->top[1] & q->mask[1]);
    pci_set_irq(&s->pci, line && !pci_msix_enabled(&s->pci) && !pci_msi_enabled(&s->pci));
}
