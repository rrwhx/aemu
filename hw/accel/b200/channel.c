/* GB100 GPFIFO packets, channel methods and doorbells. */
#include "qemu/osdep.h"
#include "qemu/emu-utils.h"
#include "gb100.h"

static bool inline_data(GB100* s, GspChannel* c, uint32_t data) {
    unsigned n = MIN(4u, c->inline_left);
    if (!n) {
        return false;
    }
    /* The destination is byte addressed. One method word can span
     * two separately mapped GPU pages, including a partial final word. */
    for (unsigned done = 0; done < n;) {
        uint64_t addr = c->inline_addr + done;
        unsigned size = MIN(n - done, 4096 - (addr & 4095));
        uint8_t* p = gb100_channel_map(s, c, addr, size, DMA_WRITE);
        if (!p) {
            return false;
        }
        for (unsigned i = 0; i < size; i++) {
            p[i] = data >> (8 * (done + i));
        }
        done += size;
    }
    c->inline_addr += n;
    c->inline_left -= n;
    return true;
}

/* Only state-setting methods participate in TRACK/PASSTHROUGH/REPLAY.
 * Replaying a register value must still perform its state side effects. */
static bool set_state(GspChannel* c, unsigned method, uint32_t value) {
    enum { TRACK,
           TRACK_FILTERED,
           PASSTHROUGH,
           REPLAY };
    unsigned word = method / 4;
    if (c->shadow_mode == REPLAY) {
        value = c->shadow[word];
    } else if (c->shadow_mode == TRACK || c->shadow_mode == TRACK_FILTERED) {
        c->shadow[word] = value;
    }
    c->state[word] = value;
    switch (method) {
    case 0x248: /* SET_CWD_REF_COUNTER */
        if (value & ~0x00ffff3fu) {
            return false;
        }
        c->counters[value & 63] = value >> 8;
        break;
    case 0x2a4:
    case 0x7b4: {
        GspAddressSpace* va = c->owner->va;
        if (!va) {
            return false;
        }
        uint64_t* window = method == 0x2a4 ? &va->shared_window : &va->local_window;
        *window = gr_address(c, method - 4);
        break;
    }
    }
    return true;
}

bool gb100_compute_method(GB100* s, GspChannel* c, unsigned m, uint32_t data) {
    switch (m) {
    case 0x110:
        return !data; /* WAIT_FOR_IDLE */
    case 0x124:       /* SET_MME_SHADOW_RAM_CONTROL */
        if (data > 3) {
            return false;
        }
        c->shadow_mode = data;
        return true;
    case 0x158 ... 0x164:
    case 0x180 ... 0x18c:
    case 0x200 ... 0x208:
    case 0x23c:
    case 0x248:
    case 0x288:
    case 0x2a0:
    case 0x2a4:
    case 0x2b0:
    case 0x2cc:
    case 0x2e4 ... 0x2ec:
    case 0x310:
    case 0x500 ... 0x51c:
    case 0x550 ... 0x558:
    case 0x790:
    case 0x794:
    case 0x7ac:
    case 0x7b0:
    case 0x7b4:
    case 0x1528:
    case 0x155c ... 0x1564:
    case 0x1574 ... 0x157c:
    case 0x25f8:
    case 0x25fc:
    case 0x2608:
    case 0x33dc:
    case 0x3400 ... 0x37fc:
        return set_state(c, m, data);
    case 0x55c ... 0x570:
    case 0xdec:
        return gb100_mme_dma(s, c, m, data);
    case 0x1b0:
        /* Pitched inline DMA is coherent at each write. FLUSH_ONLY
         * and SYSMEMBAR_DISABLE need no additional completion work. */
        if ((data & ~0x50u) != 1 || gr_state(c, 0x184) != 1 || !gr_state(c, 0x180)) {
            return false;
        }
        c->inline_addr = gr_address(c, 0x188);
        c->inline_left = gr_state(c, 0x180);
        return true;
    case 0x1b4:
        return inline_data(s, c, data);
    case 0x3800 ... 0x3bfc:
        return gb100_macro(s, c, m, data);
    case 0x21c:
    case 0x244:
    case 0x298:
    case 0x1288:
    case 0x1330:
    case 0x1334:
    case 0x1338:
    case 0x1424:
    case 0x1698: /* No simulated shader caches. */
        return true;
    case 0x114:
        if (data >= ARRAY_SIZE(c->mme) / 3) {
            return false;
        }
        c->mme_pos = data * 3;
        return true;
    case 0x118:
        if (c->mme_pos >= ARRAY_SIZE(c->mme)) {
            return false;
        }
        c->mme[c->mme_pos++] = data;
        return true;
    case 0x11c:
        c->start_pos = data;
        return data < ARRAY_SIZE(c->start);
    case 0x120:
        if (c->start_pos >= ARRAY_SIZE(c->start)) {
            return false;
        }
        c->start[c->start_pos++] = data;
        return true;
    case 0x2b4:
        c->qmd_addr = (uint64_t)data << 8;
        return true;
    case 0x2bc:
    case 0x2c0:
        c->launched = 0;
        return gb100_signal_qmd(s, c, c->qmd_addr, data);
    case 0x1b00:
    case 0x1b04:
    case 0x1b08:
        c->report[(m - 0x1b00) / 4] = data;
        return true;
    case 0x168:
    case 0x1b0c:
        return gb100_compute_report(s, c, m, data);
    default:
        return false;
    }
}

static bool submit_method(GB100* s, GspChannel* c, unsigned m, uint32_t data) {
    uint16_t* cls = &c->classes[c->push.subchannel];
    if (!m) {
        *cls = data;
        return *cls == 0xc076 || *cls == 0xc9b5 || *cls == 0xcdc0 || *cls == 0x902d;
    }
    if (push_nop(*cls, m)) {
        return true;
    }
    /* Older C76F packets present the high address word first. Normalize
     * them to SEM_EXECUTE so waiting, wrap and reduction rules are shared. */
    if (m >= 0x10 && m <= 0x18) {
        unsigned index = (m - 0x10) / 4;
        c->sem[index < 2 ? index ^ 1 : index] = data;
        return true;
    }
    if (m == 0x1c) {
        unsigned command = data & ~0x0110001fu;
        switch (data & 31) {
        case 1:
            break;
        case 2:
            command |= 1 | ((data & (1u << 24)) ? 0 : 1u << 25);
            break;
        case 4:
            command |= 3;
            break;
        case 8:
            command |= 4;
            break;
        case 16:
            command |= 6;
            break;
        default:
            return false;
        }
        return gb100_host_sem(s, c, command);
    }
    if (m >= 0x28 && m <= 0x30) {
        c->memop[(m - 0x28) / 4] = data;
        return true;
    }
    if (m == 0x34) {
        /* Synchronous memory operations and no persistent translation cache. */
        unsigned op = data >> 27;
        switch (op) {
        case 5:
            return data == 0x28000000; /* MEMBAR */
        case 9:
        case 10:
            return gb100_replay_faults(s, c, data);
        case 22: /* ACCESS_COUNTER_CLR */
            gb100_clear_access(&s->gsp, data, c->memop[2]);
            return true;
        case 14:
        case 16:
        case 17: /* L2 invalidate or flush */
            return true;
        default:
            return false;
        }
    }
    if (m == 0x78) {
        return !data; /* WAIT_FOR_IDLE */
    }
    if (*cls == 0x902d) {
        if (m >= 0x104 && m <= 0x10c) {
            c->report[(m - 0x104) / 4] = data;
            return true;
        }
        return false;
    }
    if (m >= 0x5c && m <= 0x68) {
        c->sem[(m - 0x5c) / 4] = data;
        return true;
    }
    if (m == 0x6c) {
        return gb100_host_sem(s, c, data);
    }
    if (*cls == 0xcdc0) {
        return gb100_compute_method(s, c, m, data);
    }
    return *cls == 0xc9b5 && gb100_copy_method(s, c, m, data);
}

bool gb100_channel_step(GB100* s, GspChannel* c) {
    GpuPush* pb = &c->push;
    if (c->blit_flags) {
        if (!gb100_transfer(s, c, c->blit_flags)) {
            return false;
        }
        c->pending = c->blit_flags || c->get != c->put;
        return true;
    }
    if (!pb->words) {
        uint64_t address = c->fifo + (uint64_t)c->get * 8;
        uint8_t* entry = gb100_channel_map(s, c, address, 8, DMA_READ);
        uint64_t raw = entry ? ldq_le_p(entry) : 0;
        /* Zero-length C96F entries are FIFO control operations. */
        if (entry && (raw & ~UINT64_C(0x1ffff00)) == (UINT64_C(4) << 32)) {
            c->push_base = ((raw >> 8) & 0x1ffff) << 40;
            goto consumed;
        }
        if (entry && !raw) {
            goto consumed; /* NOP */
        }
        /* Both prefetch levels issue in FIFO order. */
        if (!entry || !push_begin(pb, raw & ~(UINT64_C(1) << 41))) {
            qemu_log_mask(CPU_LOG_GB100, "gb100 invalid GPFIFO va=%#" PRIx64 " mapped=%d entry=%#" PRIx64 "\n", address, !!entry, raw);
            return false;
        }
        pb->addr |= c->push_base;
    }
    uint8_t* p = gb100_channel_map(s, c, pb->addr, 4, DMA_READ);
    if (!p) {
        qemu_log_mask(CPU_LOG_GB100, "gb100 unmapped push va=%#" PRIx64 "\n", pb->addr);
        return false;
    }
    uint32_t value;
    unsigned method;
    GpuPush before = *pb;
    bool retry = c->waiting;
    c->waiting = false;
    enum PushResult result = push_word(pb, ldl_le_p(p), &method, &value);
    if (result == PUSH_INVALID) {
        qemu_log_mask(CPU_LOG_GB100, "gb100 invalid packet va=%#" PRIx64 " word=%#x left=%u\n",
                      before.addr, ldl_le_p(p), before.words);
        return false;
    }
    if (result == PUSH_METHOD && !retry) {
        qemu_log_mask(CPU_LOG_GB100_CMD, "gb100 method channel=%#x get=%u subchannel=%u"
                                         " class=%#x method=%#x value=%#x\n",
                      c->owner->handle, c->get, pb->subchannel,
                      c->classes[pb->subchannel], method, value);
    }
    if (result == PUSH_METHOD && !submit_method(s, c, method, value)) {
        if (!c->failed) {
            qemu_log_mask(CPU_LOG_GB100, "gb100 unsupported method=%#x value=%#x\n", method, value);
        }
        return false;
    }
    if (c->waiting) {
        *pb = before;
        return true;
    }
consumed:
    if (!pb->words) {
        c->get = (c->get + 1) % c->entries;
        c->pending = c->blit_flags || c->get != c->put;
    }
    return true;
}

/* A newly allocated channel starts with GET == PUT == 0. In particular,
 * a fresh RM client may receive a USERD page owned by a previous process. */
void gb100_init_userd(PCIDevice* dev, const GspChannel* c) {
    if (c->userd_space == 2) {
        uint8_t* userd = gb100_vram((GB100*)dev, c->userd, 512);
        if (userd) {
            stl_le_p(userd + 0x8c, 0);
        }
    }
}

void gb100_submit_work(GB100* s, uint32_t token) {
    unsigned runlist = (token >> 16) & 127;
    qemu_log_mask(CPU_LOG_GB100, "gb100 doorbell token=%#x\n", token);
    const GspEngine* engine = &gb100_engines[runlist ? ENGINE_CE0 : ENGINE_GR];
    if (!s->gsp.active || runlist != engine->runlist) {
        return;
    }
    /* The RM allocation describes USERD but supplies no hardware token.
     * Bind a newly advanced USERD on its first kick. Prefer an already
     * bound token if multiple channels have been prepared. */
    GspChannel* match = NULL;
    uint32_t next = 0;
    for (GspChannel* c = s->gsp.channels; c; c = c->next) {
        if (!c->owner->scheduled || c->failed || c->engine != engine->rm ||
            c->userd_space != 2 || (c->bound && token != c->token)) {
            continue;
        }
        const uint8_t* userd = gb100_vram(s, c->userd, 512);
        if (!userd) {
            continue;
        }
        uint32_t put = ldl_le_p(userd + 0x8c);
        if (c->bound || (!match && put != c->get && put < c->entries)) {
            match = c;
            next = put;
            if (c->bound) {
                break;
            }
        }
    }
    if (match && next != match->get && next < match->entries) {
        match->bound = true;
        match->token = token;
        match->put = next;
        match->pending = true;
        device_timer_kick(&s->work);
    }
}
