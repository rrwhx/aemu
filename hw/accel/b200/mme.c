/* TU104-style macro processor for the compute channel. */
#include "qemu/osdep.h"
#include "qemu/emu-utils.h"
#include "gb100.h"

/* Turing and later store 96-bit MME instructions high word first.
 * Macro output cannot recursively invoke another macro. */
static bool macro_emit(GB100* s, GspChannel* c, uint32_t value) {
    MacroState* m = &c->macro;
    unsigned method = (m->method & 0xfff) * 4;
    m->method += (m->method >> 12) & 15;
    if (method >= 0x3800) {
        return false;
    }
    return push_nop(0xcdc0, method) || gb100_compute_method(s, c, method, value);
}

/* MME data RAM is word addressed. Preflight both ends of a page
 * crossing before publishing even the first word of a DMA write. */
static bool transfer_ram(GB100* s, GspChannel* c, unsigned first, unsigned count, bool store) {
    uint64_t addr = gr_address(c, 0x550);
    if ((addr & 3) || count > ARRAY_SIZE(c->dram) - first) {
        return false;
    }
    uint8_t* pages[1 + sizeof(c->dram) / GSP_PAGE_SIZE];
    unsigned bytes = count * 4;
    for (unsigned off = 0, i = 0; off < bytes; i++) {
        unsigned n = MIN(bytes - off, GSP_PAGE_SIZE - ((addr + off) & (GSP_PAGE_SIZE - 1)));
        pages[i] = gb100_channel_map(s, c, addr + off, n, store ? DMA_WRITE : DMA_READ);
        if (!pages[i]) {
            return false;
        }
        off += n;
    }
    unsigned start = addr & (GSP_PAGE_SIZE - 1);
    for (unsigned i = 0; i < count; i++) {
        unsigned page = (start + i * 4) / GSP_PAGE_SIZE;
        unsigned off = page ? (start + i * 4) % GSP_PAGE_SIZE : i * 4;
        if (store) {
            stl_le_p(pages[page] + off, c->dram[first + i]);
        } else {
            c->dram[first + i] = ldl_le_p(pages[page] + off);
        }
    }
    return true;
}

bool gb100_mme_dma(GB100* s, GspChannel* c, unsigned m, uint32_t data) {
    unsigned index = gr_state(c, 0x558);
    uint64_t addr = gr_address(c, 0x550);
    switch (m) {
    case 0x560: /* READ_FIFOED */
        if ((addr & 3) || c->mme_fifo_words || data > 2 * 65536) {
            return false;
        }
        c->mme_fifo_addr = addr;
        c->mme_fifo_words = data;
        return true;
    case 0x56c:
    case 0xdec: /* SYSMEMBAR, WRITE_METHOD_BARRIER */
        return data <= 1;
    }
    if (index >= ARRAY_SIZE(c->dram)) {
        return false;
    }
    switch (m) {
    case 0x55c:
    case 0x564:
        return transfer_ram(s, c, index, data, m == 0x564);
    case 0x568: { /* DMA_REDUCTION */
        unsigned size = data & 0x100 ? 8 : 4;
        if ((data & ~0x117u) || (addr & (size - 1)) || index + size / 4 > ARRAY_SIZE(c->dram)) {
            return false;
        }
        uint8_t* p = gb100_channel_map(s, c, addr, size, DMA_RW);
        if (!p) {
            return false;
        }
        Release r = {
            .size = size,
            .op = data & 7,
            .sign = data & 16,
            .payload = c->dram[index],
            .payload64 = size == 8,
        };
        if (size == 8) {
            r.payload |= (uint64_t)c->dram[index + 1] << 32;
        }
        b200_release_store(p, &r, 0);
        return true;
    }
    case 0x570: /* All preceding DMA has completed at this boundary. */
        c->dram[index] = data;
        return true;
    default:
        return false;
    }
}

/* One 96-bit word contains two ALUs with a shared source snapshot,
 * followed by two method/data outputs. Indices match the wire format. */
typedef struct MacroIssue {
    uint32_t result[11], carry;
    unsigned next;
    bool stop;
} MacroIssue;

enum { M_ZERO = 24,
       M_IMM,
       M_PAIR,
       M_IMM32,
       M_LOAD0,
       M_LOAD1 };

static uint32_t operand(const MacroState* m, const MacroIssue* insn, unsigned lane, unsigned reg) {
    const uint32_t* v = insn->result;
    switch (reg) {
    case M_IMM:
        return (int16_t)v[5 + lane];
    case M_PAIR:
        return (int16_t)v[6 - lane];
    case M_IMM32:
        return v[10];
    case M_LOAD0:
    case M_LOAD1:
        return v[reg - M_LOAD0 + 3];
    default:
        return m->regs[reg];
    }
}

static bool compare(unsigned op, uint32_t x, uint32_t y) {
    switch (op) {
    case 0:
        return (int32_t)x < (int32_t)y;
    case 1:
        return x < y;
    case 2:
        return (int32_t)x <= (int32_t)y;
    case 3:
        return x <= y;
    default:
        return x == y;
    }
}

static bool execute_alu(GspChannel* c, MacroIssue* insn, unsigned lane, uint32_t alu) {
    MacroState* m = &c->macro;
    unsigned op = alu & 31;
    uint32_t x = operand(m, insn, lane, (alu >> 10) & 31);
    uint32_t y = operand(m, insn, lane, (alu >> 15) & 31);
    unsigned imm = insn->result[5 + lane];
    uint32_t v = 0;
    switch (op) {
    case 0:
        v = x + y;
        insn->carry = v < x;
        break;
    case 1:
        v = x + y + insn->carry;
        break;
    case 2:
        v = x - y;
        insn->carry = x < y;
        break;
    case 3:
        v = x - y - insn->carry;
        break;
    case 4:
    case 6: { /* MUL, MULU */
        uint64_t product = op == 4 ? (uint64_t)((int64_t)(int32_t)x * (int32_t)y) : (uint64_t)x * y;
        insn->carry = product >> 32;
        v = product;
        break;
    }
    case 5:
        v = insn->carry;
        break;
    case 7: /* FIFO read barrier */
        if (x != 0x1000 || y != 1) {
            return false;
        }
        m->fifo = true;
        break;
    case 8:
        v = clz32(x);
        break;
    case 9:
        v = x << (y & 31);
        break;
    case 10:
        v = x >> (y & 31);
        break;
    case 11:
        v = (int32_t)x >> (y & 31);
        break;
    case 12:
        v = x & y;
        break;
    case 13:
        v = ~(x & y);
        break;
    case 14:
        v = x | y;
        break;
    case 15:
        v = x ^ y;
        break;
    case 16: { /* MERGE */
        unsigned pos = imm >> 10, bits = (imm >> 5) & 31;
        if (pos >= 32) {
            return false;
        }
        uint32_t mask = ((1u << bits) - 1) << pos;
        v = (x & ~mask) | (((y >> (imm & 31)) << pos) & mask);
        break;
    }
    case 17 ... 21:
        v = -compare(op - 17, x, y);
        break;
    case 22: { /* STATE indexes the channel method file in words. */
        unsigned word = x + y;
        if (word >= ARRAY_SIZE(c->state)) {
            return false;
        }
        v = c->state[word];
        if (word == 0x248 / 4) {
            unsigned id = v & 63;
            v = id | ((uint32_t)c->counters[id] << 8);
        }
        break;
    }
    case 23: /* LOOP */
        if (m->repeat || imm < 2 || imm > ARRAY_SIZE(c->mme) / 3 - m->pc) {
            return false;
        }
        m->first = m->pc + 1;
        m->end = m->pc + imm - 1;
        m->repeat = x ? x - 1 : 0;
        break;
    case 24:
        insn->next = m->pc + (imm & 0x7fff);
        break;
    case 25 ... 29:
        if (compare(op - 25, x, y) == !!(imm & 0x8000)) {
            int delta = sextract32(imm, 0, 13);
            if (delta == -4096) {
                insn->stop = true;
            } else {
                insn->next = m->pc + delta;
            }
        }
        break;
    case 30:
    case 31: /* Blackwell adds the immediate to the RAM index. */
        x += imm;
        if (x >= ARRAY_SIZE(c->dram)) {
            return false;
        }
        if (op == 30) {
            v = c->dram[x];
        } else {
            c->dram[x] = y;
        }
        break;
    }
    insn->result[1 + lane] = v;
    return true;
}

static unsigned load_count(unsigned reg) {
    return reg == M_LOAD1 ? 2 : reg == M_LOAD0 ? 1
                                               : 0;
}

static bool take_parameter(GB100* s, GspChannel* c, uint32_t* value) {
    MacroState* m = &c->macro;
    if (m->fifo) {
        const uint8_t* p = c->mme_fifo_words ? gb100_channel_map(s, c, c->mme_fifo_addr, 4, DMA_READ) : NULL;
        if (!p) {
            return false;
        }
        *value = ldl_le_p(p);
        c->mme_fifo_addr += 4;
        c->mme_fifo_words--;
    } else {
        *value = m->args[0];
        m->args[0] = m->args[1];
        m->count--;
    }
    return true;
}

bool gb100_macro(GB100* s, GspChannel* c, unsigned method, uint32_t value) {
    static const char predicates[][5] = {
        "UUUU",
        "TTTT",
        "FFFF",
        "TTUU",
        "FFUU",
        "TFUU",
        "TUUU",
        "FUUU",
        "UUTT",
        "UUTF",
        "UUTU",
        "UUFT",
        "UUFF",
        "UUFU",
        "UUUT",
        "UUUF",
    };
    MacroState* m = &c->macro;
    if (m->param && m->param != method) {
        return false;
    }
    if (!(method & 4)) {
        unsigned index = (method - 0x3800) / 8;
        *m = (MacroState){.pc = c->start[index], .param = method + 4};
    }
    if (!m->param || m->count == ARRAY_SIZE(m->args)) {
        return false;
    }
    m->args[m->count++] = value;
    while (m->pc < ARRAY_SIZE(c->mme) / 3 && ++m->steps <= 65536) {
        const uint32_t* inst = c->mme + m->pc * 3;
        uint64_t lo = (uint64_t)inst[1] << 32 | inst[2];
        uint32_t hi = inst[0];
        uint32_t alu[] = {lo >> 10, (lo >> 46) | (hi << 18)};
        unsigned set[] = {extract32(hi, 18, 3), extract32(hi, 25, 3)};
        unsigned emit[] = {extract32(hi, 21, 4), extract32(hi, 28, 4)};
        unsigned pred = (lo >> 5) & 31;
        const char* mask = predicates[(lo >> 1) & 15];
        MacroIssue issue = {.next = m->pc + 1};
        uint32_t* v = issue.result;
        unsigned loads = load_count(pred);
        if (pred > M_LOAD1) {
            return false;
        }
        for (unsigned i = 0; i < 2; i++) {
            unsigned a = (alu[i] >> 10) & 31, b = (alu[i] >> 15) & 31;
            if (a > M_LOAD1 || b > M_LOAD1 || ((alu[i] >> 5) & 31) > M_ZERO ||
                set[i] == 7 || emit[i] == 7 || emit[i] >= ARRAY_SIZE(issue.result)) {
                return false;
            }
            v[5 + i] = i ? extract32(hi, 2, 16) : extract64(lo, 30, 16);
            v[8 + i] = v[5 + i] >> 12;
            loads = MAX(loads, MAX(load_count(a), load_count(b)));
            if (set[i] == 4 || emit[i] == 4) {
                loads = 2;
            } else if (set[i] == 3 || emit[i] == 3) {
                loads = MAX(loads, 1u);
            }
        }
        v[10] = (v[5] << 16) | v[6];
        /* Both ALUs and both output slots share these parameter words.
         * Wait across method packets without repeating side effects. */
        if (!m->fifo && m->count < loads) {
            return true;
        }
        for (unsigned i = 0; i < loads; i++) {
            if (!take_parameter(s, c, &v[3 + i])) {
                return false;
            }
        }
        char suppress = operand(m, &issue, 0, pred) ? 'T' : 'F';
        for (unsigned i = 0; i < 2; i++) {
            if (mask[i] != suppress && !execute_alu(c, &issue, i, alu[i])) {
                return false;
            }
        }
        for (unsigned i = 0; i < 2; i++) {
            unsigned dst = (alu[i] >> 5) & 31;
            if (mask[i] != suppress && dst < M_ZERO) {
                m->regs[dst] = v[1 + i];
            }
            if (mask[i + 2] == suppress) {
                continue;
            }
            if (set[i]) {
                m->method = v[set[i]];
            }
            if (emit[i] && !macro_emit(s, c, v[emit[i]])) {
                return false;
            }
        }
        if (m->last || issue.stop) {
            m->param = 0;
            return !c->mme_fifo_words && !m->count;
        }
        m->last = lo & 1;
        if (m->pc == m->end && m->repeat) {
            m->repeat--;
            issue.next = m->first;
        }
        m->pc = issue.next;
    }
    return false;
}
