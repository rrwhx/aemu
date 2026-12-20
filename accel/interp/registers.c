#include "qemu/osdep.h"
#include "exec/target-registers.h"
#include "exec/interp-runtime.h"
#include "exec/target.h"

static uint64_t* register_slot(CPUState* cpu, unsigned reg) {
    if (reg == INTERP_REG_PC) {
        return interp_pc_slot(cpu);
    }
    return reg < interp_target.gpr_count ? &interp_gprs(cpu)[reg] : NULL;
}

bool interp_read_reg(CPUState* cpu, unsigned reg, uint64_t* value) {
    const uint64_t* slot = register_slot(cpu, reg);
    if (!slot || !value) {
        return false;
    }
    *value = interp_target.zero_reg && reg == 0 ? 0 : *slot;
    return true;
}

bool interp_write_reg(CPUState* cpu, unsigned reg, uint64_t value) {
    uint64_t* slot = register_slot(cpu, reg);
    if (!slot) {
        return false;
    }
    if (interp_target.zero_reg && reg == 0) {
        return true;
    }
    *slot = interp_target.word_bits == 32 ? (uint32_t)value : value;
    if (reg == INTERP_REG_PC) {
        cpu->runtime.halted = false;
    }
    return true;
}

const char* interp_reg_name(unsigned reg, char name[16]) {
    if (reg == INTERP_REG_PC) {
        return "pc";
    }
    if (reg >= interp_target.gpr_count) {
        return NULL;
    }
    if (interp_target.gpr_names && interp_target.gpr_names[reg]) {
        return interp_target.gpr_names[reg];
    }
    snprintf(name, 16, "%c%u", interp_target.gpr_prefix, reg);
    return name;
}

void interp_dump_registers(CPUState* cpu, FILE* out) {
    fprintf(out, "pc=0x%016" PRIx64 "\n", interp_current_pc(cpu));
    for (unsigned reg = 0; reg < interp_target.gpr_count; reg++) {
        char name[16];
        uint64_t value;
        if (!interp_read_reg(cpu, reg, &value)) {
            continue;
        }
        fprintf(out, "%-7s=0x%016" PRIx64 "%c", interp_reg_name(reg, name), value,
                (reg & 3) == 3 ? '\n' : ' ');
    }
}

static void interp_dump_float(FILE* out, unsigned reg, uint64_t bits) {
    uint32_t low = bits;
    float f;
    double d;
    memcpy(&f, &low, sizeof(f));
    memcpy(&d, &bits, sizeof(d));
    fprintf(out, "f%02u   {f = 0x%08" PRIx32 ", d = 0x%016" PRIx64 "} {f = %.6f, d = %.12f}\n", reg, low, bits, f, d);
}

bool interp_reg_lanes(InterpRegister* reg, const char* prefix, unsigned index,
                      void* lanes, unsigned bytes) {
    snprintf(reg->info.name, sizeof(reg->info.name), "%s%u", prefix, index);
    reg->info.size = bytes;
    reg->info.writable = true;
    reg->lanes = lanes;
    return true;
}

bool interp_reg_scalar(InterpRegister* reg, unsigned index, const InterpScalar* regs,
                       unsigned count) {
    if (index >= count) {
        return false;
    }
    snprintf(reg->info.name, sizeof(reg->info.name), "%s", regs[index].name);
    reg->info.size = regs[index].size ? regs[index].size : sizeof(regs[index].value);
    reg->scalar = regs[index].value;
    return true;
}

static bool register_view(CPUState* cpu, AemuRegGroup group, unsigned index, InterpRegister* reg) {
    *reg = (InterpRegister){0};
    if (group == AEMU_REG_GPR) {
        if (index > interp_target.gpr_count) {
            return false;
        }
        char name[16];
        reg->number = index == interp_target.gpr_count ? INTERP_REG_PC : index;
        snprintf(reg->info.name, sizeof(reg->info.name), "%s", interp_reg_name(reg->number, name));
        reg->info.size = interp_target.word_bits / 8;
        reg->info.writable = true;
        return interp_read_reg(cpu, reg->number, &reg->scalar);
    }
    return group >= AEMU_REG_FP && group <= AEMU_REG_CONTROL &&
           interp_target_reg(cpu, group, index, reg);
}

bool interp_reg_info(CPUState* cpu, AemuRegGroup group, unsigned index, AemuRegInfo* info) {
    InterpRegister reg;
    if (!info || !register_view(cpu, group, index, &reg)) {
        return false;
    }
    *info = reg.info;
    return true;
}

static bool register_matches(const char* label, const char* name) {
    /* The traditional FP display pads register numbers to two digits. */
    size_t prefix = strcspn(label, "0123456789");
    if (label[prefix] && !strncasecmp(label, name, prefix) && name[prefix] == '0' &&
        !strcmp(label + prefix, name + prefix + 1)) {
        return true;
    }
    const char* alias = strchr(label, '/');
    return !strcasecmp(label, name) ||
           (alias && (!strcasecmp(alias + 1, name) ||
                      ((size_t)(alias - label) == strlen(name) &&
                       !strncasecmp(label, name, alias - label))));
}

static bool find_register(CPUState* cpu, const char* name, InterpRegister* reg) {
    if (!name || !*name) {
        return false;
    }
    for (unsigned group = AEMU_REG_GPR; group <= AEMU_REG_CONTROL; group++) {
        for (unsigned i = 0; register_view(cpu, group, i, reg); i++) {
            if (register_matches(reg->info.name, name)) {
                return true;
            }
        }
    }
    return false;
}

bool interp_lookup_reg(CPUState* cpu, const char* name, AemuRegInfo* info) {
    InterpRegister reg;
    if (!info || !find_register(cpu, name, &reg)) {
        return false;
    }
    *info = reg.info;
    return true;
}

static uint64_t read_lane(const InterpRegister* reg, unsigned offset) {
    if (!reg->lanes) {
        return reg->scalar;
    }
    if (reg->high && offset == 8) {
        return *reg->high;
    }
    uint64_t word;
    memcpy(&word, (uint8_t*)reg->lanes + offset, sizeof(word));
    return word;
}

bool interp_read_register(CPUState* cpu, const char* name, void* data, size_t size) {
    InterpRegister reg;
    if (!data || !find_register(cpu, name, &reg) || reg.info.size != size) {
        return false;
    }
    for (unsigned offset = 0; offset < size; offset += 8) {
        uint64_t word = read_lane(&reg, offset);
        for (unsigned i = 0; i < 8 && offset + i < size; i++) {
            ((uint8_t*)data)[offset + i] = word >> (8 * i);
        }
    }
    return true;
}

bool interp_write_register(CPUState* cpu, const char* name, const void* data, size_t size) {
    InterpRegister reg;
    if (!data || !find_register(cpu, name, &reg) || !reg.info.writable || reg.info.size != size) {
        return false;
    }
    for (unsigned offset = 0; offset < size; offset += 8) {
        uint64_t word = 0;
        for (unsigned i = 0; i < 8 && offset + i < size; i++) {
            word |= (uint64_t)((const uint8_t*)data)[offset + i] << (8 * i);
        }
        if (!reg.lanes) {
            return interp_write_reg(cpu, reg.number, word);
        }
        if (reg.high && offset == 8) {
            *reg.high = word;
        } else {
            /* A short predicate may end partway through a host lane. */
            if (size - offset < 8) {
                word |= read_lane(&reg, offset) & (UINT64_MAX << (8 * (size - offset)));
            }
            memcpy((uint8_t*)reg.lanes + offset, &word, sizeof(word));
        }
    }
    if (reg.written) {
        reg.written(cpu, reg.number);
    }
    return true;
}

static void dump_value(FILE* out, const InterpRegister* reg, const char* label) {
    fprintf(out, "%s=0x", label);
    for (unsigned end = reg->info.size; end;) {
        unsigned start = (end - 1) & ~7u;
        uint64_t word = read_lane(reg, start);
        for (unsigned i = end; i > start; i--) {
            fprintf(out, "%02x", (unsigned)(word >> (8 * (i - start - 1))) & 255);
        }
        end = start;
    }
    fputc('\n', out);
}

/* Keep the traditional FP log labels while reading the same register views
 * used by the monitor and the core library. */
void interp_dump_fp_bank(CPUState* cpu, FILE* out, AemuRegGroup group, const char* prefix) {
    InterpRegister reg;
    size_t length = strlen(prefix);
    for (unsigned i = 0; register_view(cpu, group, i, &reg); i++) {
        if (strncmp(reg.info.name, prefix, length)) {
            break;
        }
        if (reg.info.size == 8) {
            interp_dump_float(out, i, read_lane(&reg, 0));
        } else if (reg.high) {
            dump_value(out, &reg, reg.info.name);
        } else {
            char name[24];
            snprintf(name, sizeof(name), "%s%02u", prefix, i);
            dump_value(out, &reg, name);
        }
    }
}

bool interp_dump_register(CPUState* cpu, FILE* out, const char* name) {
    InterpRegister reg;
    if (!find_register(cpu, name, &reg)) {
        return false;
    }
    dump_value(out, &reg, reg.info.name);
    return true;
}

void interp_dump_vectors(CPUState* cpu, FILE* out, const char* prefix) {
    InterpRegister reg;
    bool found = false;
    for (unsigned i = 0; register_view(cpu, AEMU_REG_VECTOR, i, &reg); i++) {
        if (!prefix || !strncmp(reg.info.name, prefix, strlen(prefix))) {
            dump_value(out, &reg, reg.info.name);
            found = true;
        }
    }
    if (!found) {
        fputs("No active vector registers.\n", out);
    }
}

void interp_dump_csrs(CPUState* cpu, FILE* out) {
    InterpRegister reg;
    unsigned i;
    for (i = 0; register_view(cpu, AEMU_REG_CONTROL, i, &reg); i++) {
        fprintf(out, "%s=%016" PRIx64 "%c", reg.info.name, reg.scalar, (i % 3 == 2) ? '\n' : ' ');
    }
    if (i % 3) {
        fputc('\n', out);
    }
}
