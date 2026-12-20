/* PCI configuration space is shared by ECAM and legacy configuration cycles. */
#include "qemu/osdep.h"
#include "pci-internal.h"

void pci_config_writable(PCIDevice* dev, unsigned offset, unsigned size) {
    PCIState* s = dev->state;
    assert(offset <= sizeof(dev->config) && size <= sizeof(dev->config) - offset);
    memset(s->writable + offset, 0xff, size);
}

/* Conventional and extended capabilities have separate, dword-aligned
 * lists. Link the new header only after the entire capability fits. */
static unsigned reserve_cap(PCICapList* list, unsigned length, unsigned limit) {
    unsigned pos = list->end;
    if (length > limit - pos) {
        errno = ENOSPC;
        return 0;
    }
    list->end = QEMU_ALIGN_UP(pos + length, 4);
    return pos;
}

unsigned pci_add_capability(PCIDevice* dev, uint8_t id, unsigned length) {
    PCICapList* list = &dev->state->caps;
    if (length < 2) {
        errno = EINVAL;
        return 0;
    }
    unsigned pos = reserve_cap(list, length, PCI_CFG_SPACE_SIZE);
    if (pos) {
        dev->config[PCI_STATUS] |= PCI_STATUS_CAP_LIST;
        dev->config[list->last ? list->last + PCI_CAP_LIST_NEXT : PCI_CAPABILITY_LIST] = pos;
        dev->config[pos] = id;
        list->last = pos;
    }
    return pos;
}

unsigned pci_add_ext_capability(PCIDevice* dev, uint16_t id, unsigned version, unsigned length) {
    PCICapList* list = &dev->state->ext_caps;
    if (!id || id == UINT16_MAX || !version || version > 15 || length < 4) {
        errno = EINVAL;
        return 0;
    }
    unsigned pos = reserve_cap(list, length, sizeof(dev->config));
    if (pos) {
        if (list->last) {
            uint8_t* prev = dev->config + list->last;
            stl_le_p(prev, ldl_le_p(prev) | (pos << 20));
        }
        stl_le_p(dev->config + pos, id | (version << 16));
        list->last = pos;
    }
    return pos;
}

static bool endpoint_caps(PCIDevice* dev) {
    PCIState* s = dev->state;
    if (dev->ops->express_offset) {
        unsigned pos = dev->ops->express_offset;
        if (pos < s->caps.end || pos >= PCI_CFG_SPACE_SIZE || (pos & 3)) {
            errno = EINVAL;
            return false;
        }
        s->caps.end = pos;
    }
    unsigned pcie = pci_add_capability(dev, PCI_CAP_ID_EXP, 0x3c);
    unsigned pm = pci_add_capability(dev, PCI_CAP_ID_PM, PCI_PM_SIZEOF);
    unsigned dsn = pci_add_ext_capability(dev, PCI_EXT_CAP_ID_DSN, 1, PCI_EXT_CAP_DSN_SIZEOF);
    if (!pcie || !pm || !dsn) {
        return false;
    }
    s->express = pcie;
    s->pm = pm;
    uint8_t* cap = dev->config + pcie;
    stw_le_p(cap + PCI_EXP_FLAGS, 2 | (PCI_EXP_TYPE_ENDPOINT << 4));
    stl_le_p(cap + PCI_EXP_DEVCAP, PCI_EXP_DEVCAP_RBER | PCI_EXP_DEVCAP_FLR | 1);
    stw_le_p(cap + PCI_EXP_DEVCTL, 0x2000);
    pci_config_writable(dev, pcie + PCI_EXP_DEVCTL, 2);
    stl_le_p(cap + PCI_EXP_LNKCAP, 3 | (8 << 4));
    stw_le_p(cap + PCI_EXP_LNKSTA, 3 | (8 << 4));
    stl_le_p(cap + PCI_EXP_LNKCAP2, 0x0e);
    if (dev->ops->atomic_requester) {
        s->writable[pcie + PCI_EXP_DEVCTL2] = PCI_EXP_DEVCTL2_ATOMIC_REQ;
    }

    /* D0 and D3hot only. This function retains its state in D3hot. */
    stw_le_p(dev->config + pm + PCI_PM_PMC, 3);
    stw_le_p(dev->config + pm + PCI_PM_CTRL, PCI_PM_CTRL_NO_SOFT_RESET);
    s->writable[pm + PCI_PM_CTRL] = PCI_PM_CTRL_STATE_MASK;

    stq_le_p(dev->config + dsn + 4, pci_device_serial(dev));
    return true;
}

bool pci_config_init(PCIDevice* dev, uint16_t vendor, uint16_t device,
                     uint32_t class_code, uint8_t revision) {
    PCIState* s = dev->state;
    s->caps.end = PCI_STD_HEADER_SIZEOF;
    s->ext_caps.end = PCI_CFG_SPACE_SIZE;
    stw_le_p(dev->config + PCI_VENDOR_ID, vendor);
    stw_le_p(dev->config + PCI_DEVICE_ID, device);
    stl_le_p(dev->config + PCI_REVISION_ID, (class_code << 8) | revision);
    stw_le_p(dev->config + PCI_SUBSYSTEM_VENDOR_ID, vendor);
    stw_le_p(dev->config + PCI_SUBSYSTEM_ID, device);
    stw_le_p(s->writable + PCI_COMMAND, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER |
                                            PCI_COMMAND_INTX_DISABLE | PCI_COMMAND_SERR | PCI_COMMAND_PARITY);
    s->writable[PCI_CACHE_LINE_SIZE] = 0xff;
    s->writable[PCI_LATENCY_TIMER] = 0xff;
    if (!dev->devfn) {
        return true;
    }
    dev->config[PCI_INTERRUPT_PIN] = 1;
    dev->config[PCI_INTERRUPT_LINE] = dev->bus->host.intx[(dev->devfn >> 3) & 3].n;
    s->writable[PCI_INTERRUPT_LINE] = 0xff;
    return endpoint_caps(dev);
}

bool pci_in_d0(const PCIDevice* dev) {
    unsigned pm = dev->state->pm;
    return !pm || !(dev->config[pm + PCI_PM_CTRL] & PCI_PM_CTRL_STATE_MASK);
}

bool pci_atomic_enabled(const PCIDevice* dev) {
    unsigned pos = dev->state->express;
    return pos && dev->ops->atomic_requester &&
           (dev->config[pos + PCI_EXP_DEVCTL2] & PCI_EXP_DEVCTL2_ATOMIC_REQ);
}

uint32_t pci_config_read(PCIDevice* dev, unsigned offset, unsigned size) {
    if (dev->ops->config_access) {
        dev->ops->config_access(dev, offset, size, false);
    }
    return ldn_le_p(dev->config + offset, size);
}

void pci_config_write(PCIDevice* dev, unsigned offset, uint32_t data, unsigned size) {
    PCIState* s = dev->state;
    bool was_d0 = pci_in_d0(dev);
    for (unsigned i = 0; i < size; i++) {
        unsigned pos = offset + i;
        uint8_t mask = s->writable[pos];
        uint8_t old = dev->config[pos];
        uint8_t value = (old & ~mask) | (data & mask);
        if (pos == PCI_STATUS + 1) {
            /* Only the error bits in the high status byte are write-one-to-clear. */
            const unsigned errors = PCI_STATUS_PARITY | PCI_STATUS_SIG_TARGET_ABORT |
                                    PCI_STATUS_REC_TARGET_ABORT | PCI_STATUS_REC_MASTER_ABORT |
                                    PCI_STATUS_SIG_SYSTEM_ERROR | PCI_STATUS_DETECTED_PARITY;
            value &= ~(data & (errors >> 8));
        }
        if (s->pm && pos == s->pm + PCI_PM_CTRL) {
            unsigned state = value & PCI_PM_CTRL_STATE_MASK;
            if (state == 1 || state == 2) {
                value = old; /* Unsupported D1/D2 transitions are ignored. */
            }
        }
        dev->config[pos] = value;
        data >>= 8;
    }

    if (s->express) {
        uint8_t* ctrl = dev->config + s->express + PCI_EXP_DEVCTL;
        if (lduw_le_p(ctrl) & PCI_EXP_DEVCTL_BCR_FLR) {
            /* Write-one trigger. There are no outstanding host transactions
             * between callbacks in the single-threaded device model. */
            stw_le_p(ctrl, lduw_le_p(ctrl) & ~PCI_EXP_DEVCTL_BCR_FLR);
            if (was_d0) {
                pci_function_reset(dev);
                return;
            }
        }
    }

    if (offset >= PCI_CFG_SPACE_SIZE) {
        pci_rebar_update(dev, offset, size, false);
    }
    bool power_changed = was_d0 != pci_in_d0(dev);
    bool command_changed = offset < PCI_COMMAND + 2 && offset + size > PCI_COMMAND;
    if (command_changed || power_changed) {
        pci_update_access(dev);
    }
    if (dev->ops->config_access) {
        dev->ops->config_access(dev, offset, size, true);
    }
    if (command_changed || power_changed ||
        (s->msix && offset >= s->msix && offset < s->msix + 4) ||
        (s->msi && offset >= s->msi && offset < s->msi + 4)) {
        pci_irq_update(dev);
    }
}
