/* PCI interrupt routing, message delivery and MSI-X table state. */
#include "qemu/osdep.h"
#include "pci-internal.h"

enum { MSIX_ENTRY = 16 };

static bool cap_enabled(PCIDevice* dev, unsigned cap, unsigned flag) {
    return cap && (lduw_le_p(dev->config + cap + PCI_CAP_FLAGS) & flag);
}

bool pci_msix_enabled(PCIDevice* dev) {
    return cap_enabled(dev, dev->state->msix, PCI_MSIX_FLAGS_ENABLE);
}

bool pci_msi_enabled(PCIDevice* dev) {
    return !pci_msix_enabled(dev) && cap_enabled(dev, dev->state->msi, PCI_MSI_FLAGS_ENABLE);
}

/* A shared line falls only when its last source deasserts. Disabling
 * legacy delivery masks the wire, leaving the device's request intact. */
static void update_intx(PCIDevice* dev) {
    PCIBus* bus = dev->bus;
    PCIState* s = dev->state;
    bool active = s->asserted && pci_in_d0(dev) && !(pci_command(dev) & PCI_COMMAND_INTX_DISABLE) &&
                  !pci_msix_enabled(dev) && !pci_msi_enabled(dev);
    if (s->routed != active) {
        unsigned pin = (dev->devfn >> 3) & 3;
        s->routed = active;
        if (active) {
            bus->intx_users[pin]++;
        } else {
            bus->intx_users[pin]--;
        }
        qemu_set_irq(&bus->host.intx[pin], bus->intx_users[pin] != 0);
    }
}

void pci_set_irq(PCIDevice* dev, bool level) {
    dev->state->asserted = level;
    if (level) {
        dev->config[PCI_STATUS] |= PCI_STATUS_INTERRUPT;
    } else {
        dev->config[PCI_STATUS] &= ~PCI_STATUS_INTERRUPT;
    }
    update_intx(dev);
}

static void send_message(PCIDevice* dev, uint64_t address, uint32_t data) {
    const PCIHostConfig* host = &dev->bus->host;
    if (host->msi && dev->dma.enabled) {
        host->msi(host->opaque, address, data);
    }
}

/* A programmed entry remains a valid route when masked. The PCI
 * layer records its pending bit until the guest unmasks it. */
bool pci_msix_configured(PCIDevice* dev, unsigned vector) {
    PCIState* s = dev->state;
    return vector < s->vectors && (ldq_le_p(s->entries + vector * MSIX_ENTRY) & ~UINT64_C(3));
}

static bool msix_masked(PCIDevice* dev, unsigned vector) {
    PCIState* s = dev->state;
    return cap_enabled(dev, s->msix, PCI_MSIX_FLAGS_MASKALL) ||
           (s->entries[vector * MSIX_ENTRY + PCI_MSIX_ENTRY_VECTOR_CTRL] & 1);
}

void pci_notify(PCIDevice* dev, unsigned vector) {
    PCIState* s = dev->state;
    if (pci_msix_enabled(dev)) {
        if (vector >= s->vectors) {
            return;
        }
        uint8_t* pending = s->pending + vector / 8;
        unsigned mask = 1u << (vector & 7);
        if (msix_masked(dev, vector) || !dev->dma.enabled) {
            *pending |= mask;
            return;
        }
        *pending &= ~mask;
        const uint8_t* entry = s->entries + vector * MSIX_ENTRY;
        send_message(dev, ldq_le_p(entry) & ~UINT64_C(3), ldl_le_p(entry + PCI_MSIX_ENTRY_DATA));
    } else if (pci_msi_enabled(dev)) {
        const uint8_t* cap = dev->config + s->msi;
        send_message(dev, ldq_le_p(cap + PCI_MSI_ADDRESS_LO), lduw_le_p(cap + PCI_MSI_DATA_64));
    } else {
        pci_set_irq(dev, true);
    }
}

static void signal_irq(void* opaque, int vector, int level) {
    if (level) {
        pci_notify(opaque, vector);
    } else {
        pci_set_irq(opaque, false);
    }
}

IRQState pci_irq(PCIDevice* dev, unsigned vector) {
    return (IRQState){.handler = signal_irq, .opaque = dev, .n = vector};
}

bool pci_dma_msi(PCIDevice* dev, uint64_t address, uint32_t data) {
    if (!pci_msi_enabled(dev) || !dev->dma.enabled) {
        return false;
    }
    const uint8_t* cap = dev->config + dev->state->msi;
    if (address != ldq_le_p(cap + PCI_MSI_ADDRESS_LO) || data != lduw_le_p(cap + PCI_MSI_DATA_64)) {
        return false;
    }
    send_message(dev, address, data);
    return true;
}

static void retry_msix(PCIDevice* dev, unsigned vector) {
    PCIState* s = dev->state;
    if ((s->pending[vector / 8] & (1u << (vector & 7))) && pci_msix_enabled(dev)) {
        pci_notify(dev, vector);
    }
}

bool pci_add_msi(PCIDevice* dev) {
    PCIState* s = dev->state;
    if (s->msi) {
        errno = EEXIST;
        return false;
    }
    unsigned pos = pci_add_capability(dev, PCI_CAP_ID_MSI, 16);
    if (!pos) {
        return false;
    }
    s->msi = pos;
    dev->config[pos + PCI_MSI_FLAGS] = PCI_MSI_FLAGS_64BIT;
    s->writable[pos + PCI_MSI_FLAGS] = PCI_MSI_FLAGS_ENABLE;
    stl_le_p(s->writable + pos + PCI_MSI_ADDRESS_LO, 0xfffffffc);
    stl_le_p(s->writable + pos + PCI_MSI_ADDRESS_HI, UINT32_MAX);
    stw_le_p(s->writable + pos + PCI_MSI_DATA_64, UINT16_MAX);
    return true;
}

static unsigned pba_size(unsigned vectors) {
    return DIV_ROUND_UP(vectors, 64) * 8;
}

/* Clear pending MSI-X messages without disturbing the programmed table. */
void pci_msix_clear_pending(PCIDevice* dev) {
    PCIState* s = dev->state;
    if (s->msix) {
        memset(s->pending, 0, pba_size(s->vectors));
    }
}

bool pci_add_msix(PCIDevice* dev, unsigned vectors, unsigned bar,
                  uint32_t table, uint32_t pba) {
    PCIState* s = dev->state;
    if (s->msix) {
        errno = EEXIST;
        return false;
    }
    if (!vectors || vectors > 2048 || bar >= BAR_COUNT || (table & 7) || (pba & 7)) {
        errno = EINVAL;
        return false;
    }
    uint64_t table_end = (uint64_t)table + MSIX_ENTRY * vectors;
    uint64_t pba_end = (uint64_t)pba + pba_size(vectors);
    uint64_t minimum = s->bar[bar].size;
    if (s->bar[bar].resize) {
        minimum = pci_min_bar_size(pci_bar_sizes(dev, s->bar[bar].resize));
    }
    if (table_end > minimum || pba_end > minimum || (pba < table_end && table < pba_end)) {
        errno = EINVAL;
        return false;
    }
    /* Publish the capability and vector count only with a complete table. */
    uint8_t* entries = calloc(1, MSIX_ENTRY * vectors + pba_size(vectors));
    if (!entries) {
        return false;
    }
    unsigned pos = pci_add_capability(dev, PCI_CAP_ID_MSIX, PCI_CAP_MSIX_SIZEOF);
    if (!pos) {
        free(entries);
        return false;
    }
    s->vectors = vectors;
    s->entries = entries;
    s->pending = s->entries + MSIX_ENTRY * vectors;
    s->msix = pos;
    s->msix_bar = bar;
    s->msix_end = MAX(table_end, pba_end);
    s->table = table;
    s->pba = pba;
    stw_le_p(dev->config + pos + PCI_MSIX_FLAGS, vectors - 1);
    stw_le_p(s->writable + pos + PCI_MSIX_FLAGS, PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL);
    stl_le_p(dev->config + pos + PCI_MSIX_TABLE, table | bar);
    stl_le_p(dev->config + pos + PCI_MSIX_PBA, pba | bar);
    return true;
}

bool pci_msix_access(PCIDevice* dev, unsigned bar, uint64_t off,
                     unsigned size, uint64_t* value, bool write) {
    PCIState* s = dev->state;
    if (!s->msix || bar != s->msix_bar) {
        return false;
    }
    if (off - s->pba < pba_size(s->vectors)) {
        if (!write) {
            *value = ldn_le_p(s->pending + (off - s->pba), size);
        }
        return true;
    }
    if (off - s->table >= s->vectors * MSIX_ENTRY) {
        return false;
    }
    unsigned offset = off - s->table;
    if (write) {
        unsigned vector = offset / MSIX_ENTRY;
        uint8_t* entry = s->entries + vector * MSIX_ENTRY;
        stn_le_p(s->entries + offset, size, *value);
        stl_le_p(entry + PCI_MSIX_ENTRY_VECTOR_CTRL, entry[PCI_MSIX_ENTRY_VECTOR_CTRL] & 1);
        retry_msix(dev, vector);
    } else {
        *value = ldn_le_p(s->entries + offset, size);
    }
    return true;
}

/* A change to interrupt controls, bus mastering or PM can release a
 * pending message. The endpoint may also have a level source to refresh. */
void pci_irq_update(PCIDevice* dev) {
    update_intx(dev);
    if (pci_msix_enabled(dev) && dev->dma.enabled) {
        for (unsigned i = 0; i < dev->state->vectors; i++) {
            retry_msix(dev, i);
        }
    }
    if (pci_in_d0(dev) && dev->ops->irq_changed) {
        dev->ops->irq_changed(dev);
    }
}

void pci_irq_reset(PCIDevice* dev) {
    PCIState* s = dev->state;
    pci_set_irq(dev, false);
    if (s->msix) {
        memset(s->entries, 0, s->vectors * MSIX_ENTRY + pba_size(s->vectors));
        for (unsigned i = 0; i < s->vectors; i++) {
            s->entries[i * MSIX_ENTRY + PCI_MSIX_ENTRY_VECTOR_CTRL] = 1;
        }
    }
}
