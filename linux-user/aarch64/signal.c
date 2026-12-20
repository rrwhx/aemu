/* SPDX-License-Identifier: GPL-2.0-or-later */
/* AArch64 Linux sigcontext records. Scalable register payloads are byte streams. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "exec/interp-runtime.h"
#include "linux-user/signal.h"
#include "linux-user/mmap.h"
#include "linux-user/uaccess.h"

enum {
    FPSIMD,
    ESR,
    FPMR,
    SVE,
    TPIDR2,
    ZA,
    ZT,
    GCS,
    EXTRA,
    RECORDS,
    CONTEXT_SIZE = 4096,
    FRAME_MAX = 256 * 1024,
    FPSIMD_SIZE = 528,
    SHORT_RECORD = 16,
    EXTRA_SIZE = 32,
    ZT_SIZE = 80,
};

static const uint32_t magics[RECORDS] = {
    [FPSIMD] = 0x46508001,
    [ESR] = 0x45535201,
    [FPMR] = 0x46504d52,
    [SVE] = 0x53564501,
    [TPIDR2] = 0x54504902,
    [ZA] = 0x54366345,
    [ZT] = 0x5a544e01,
    [GCS] = 0x47435300,
    [EXTRA] = 0x45585401,
};

typedef struct ArmRtFrame {
    LinuxRtFrame64 prefix;
    uint64_t fault_address, regs[31], sp, pc, pstate, padding;
    uint8_t records[CONTEXT_SIZE];
} ArmRtFrame;

typedef struct SignalRecord {
    const uint8_t* data;
    size_t size;
} SignalRecord;

_Static_assert(offsetof(ArmRtFrame, records) == 0x250, "AArch64 realtime signal frame layout");

static const uint8_t trampoline[] = {0x68, 0x11, 0x80, 0xd2, 1, 0, 0, 0xd4};

static size_t sve_size(unsigned vl) {
    return QEMU_ALIGN_UP(SHORT_RECORD + 32 * vl + (A64_FFR + 1) * (vl / 8), 16);
}

static void save_sve(const CPUArchState* a, uint8_t* data, unsigned vl) {
    stw_le_p(data + 8, vl);
    stw_le_p(data + 10, !!(a->svcr & A64_SVCR_SM));
    data += SHORT_RECORD;
    for (unsigned i = 0; i < 32; ++i, data += vl) {
        for (unsigned j = 0; j < vl / 8; ++j) {
            stq_le_p(data + j * 8, a->v[i][j]);
        }
    }
    for (unsigned i = 0; i <= A64_FFR; ++i, data += vl / 8) {
        for (unsigned j = 0; j < vl / 8; ++j) {
            data[j] = a->sve_p[i][j / 8] >> (8 * (j % 8));
        }
    }
}

bool linux_user_arch_signal_frame(CPUState* cpu, int sig, const LinuxSigAction* action,
                                  uint64_t stack_top, LinuxSigStack old_stack) {
    CPUArchState* a = cpu_env(cpu);
    const LinuxUserFault* fault = &cpu->runtime.user.fault;
    unsigned vl = a64_vector_length(a);
    unsigned za_bytes = (a->svcr & A64_SVCR_ZA) ? a->sme_vl * a->sme_vl : 0;
    size_t sizes[RECORDS] = {
        [FPSIMD] = FPSIMD_SIZE,
        [ESR] = fault->trap ? SHORT_RECORD : 0,
        [FPMR] = cpu_isar_feature(aa64_f8cvt, a) ? SHORT_RECORD : 0,
        [SVE] = vl ? sve_size(vl) : 0,
        [TPIDR2] = a->sme_vl ? SHORT_RECORD : 0,
        [GCS] = cpu_isar_feature(aa64_gcs, a) ? 32 : 0,
        [ZA] = a->sme_vl ? SHORT_RECORD + za_bytes : 0,
        [ZT] = za_bytes ? ZT_SIZE : 0,
    };
    size_t pos = offsetof(ArmRtFrame, records), extra = 0, offsets[RECORDS];
    size_t limit = sizeof(ArmRtFrame) - SHORT_RECORD - EXTRA_SIZE;
    for (unsigned i = 0; i < EXTRA; ++i) {
        if (!extra && pos + sizes[i] > limit) {
            extra = pos;
            pos += EXTRA_SIZE + SHORT_RECORD;
        }
        offsets[i] = pos;
        pos += sizes[i];
    }
    size_t unwind = MAX(pos + SHORT_RECORD, sizeof(ArmRtFrame));
    size_t total = unwind + 16;
    uint64_t frame_addr;
    if (!linux_user_signal_frame_address(stack_top, total, old_stack, &frame_addr)) {
        return false;
    }
    uint64_t restorer = action->flags & LINUX_SA_RESTORER ? action->restorer : linux_user_sigtramp(cpu, trampoline, sizeof(trampoline));
    if (!restorer) {
        return false;
    }
    ArmRtFrame* frame = calloc(1, total);
    if (!frame) {
        return false;
    }

    linux_user_save_rt_prefix(cpu, &frame->prefix, sig, old_stack);
    frame->fault_address = cpu_to_le64(fault->address);
    frame->sp = cpu_to_le64(a->x[31]);
    frame->pc = cpu_to_le64(cpu_env(cpu)->pc);
    frame->pstate = cpu_to_le64(a->pstate);
    for (unsigned i = 0; i < 31; ++i) {
        frame->regs[i] = cpu_to_le64(a->x[i]);
    }

    uint8_t* raw = (uint8_t*)frame;
    for (unsigned i = 0; i < EXTRA; ++i) {
        if (sizes[i]) {
            stl_le_p(raw + offsets[i], magics[i]);
            stl_le_p(raw + offsets[i] + 4, sizes[i]);
        }
    }
    uint8_t* fp = raw + offsets[FPSIMD];
    stl_le_p(fp + 8, a->fpsr);
    stl_le_p(fp + 12, a->fpcr);
    for (unsigned i = 0; i < 32; ++i) {
        stq_le_p(fp + 16 + i * 16, a->v[i][0]);
        stq_le_p(fp + 24 + i * 16, a->v[i][1]);
    }
    if (sizes[ESR]) {
        stq_le_p(raw + offsets[ESR] + 8, fault->trap);
    }
    if (sizes[FPMR]) {
        stq_le_p(raw + offsets[FPMR] + 8, a->fpmr);
    }
    if (sizes[SVE]) {
        save_sve(a, raw + offsets[SVE], vl);
    }
    if (sizes[ZA]) {
        stq_le_p(raw + offsets[TPIDR2] + 8, a->tpidr2_el0);
        stw_le_p(raw + offsets[ZA] + 8, a->sme_vl);
        for (unsigned i = 0; i < za_bytes / 8; ++i) {
            stq_le_p(raw + offsets[ZA] + SHORT_RECORD + i * 8, a->za[i]);
        }
    }
    if (sizes[ZT]) {
        stw_le_p(raw + offsets[ZT] + 8, 1);
        for (unsigned i = 0; i < 8; ++i) {
            stq_le_p(raw + offsets[ZT] + SHORT_RECORD + i * 8, a->zt0[i]);
        }
    }
    if (extra) {
        size_t base = extra + EXTRA_SIZE + SHORT_RECORD;
        stl_le_p(raw + extra, magics[EXTRA]);
        stl_le_p(raw + extra + 4, EXTRA_SIZE);
        stq_le_p(raw + extra + 8, frame_addr + base);
        stl_le_p(raw + extra + 16, pos + SHORT_RECORD - base);
    }
    void *cap = NULL, *link = NULL;
    uint64_t gcspr = a->gcspr;
    if (sizes[GCS]) {
        if (a->gcs_mode & 1) {
            gcspr -= 8;
            cap = linux_user_shadow_lookup(cpu, gcspr, 8);
            link = linux_user_shadow_lookup(cpu, gcspr - 8, 8);
            if (!cap || !link) {
                free(frame);
                return false;
            }
        }
        stq_le_p(raw + offsets[GCS] + 8, gcspr);
        stq_le_p(raw + offsets[GCS] + 16, a->gcs_mode);
    }
    stq_le_p(raw + unwind, a->x[29]);
    stq_le_p(raw + unwind + 8, a->x[30]);
    bool copied = copy_to_user(cpu, frame_addr, frame, total);
    free(frame);
    if (!copied) {
        return false;
    }

    if (cap) {
        stq_le_p(cap, gcspr & ~UINT64_C(4095));
        stq_le_p(link, restorer);
        a->gcspr = gcspr - 8;
    }
    a->x[0] = sig;
    if (action->flags & LINUX_SA_SIGINFO) {
        a->x[1] = frame_addr;
        a->x[2] = frame_addr + offsetof(LinuxRtFrame64, flags);
    }
    a->x[29] = frame_addr + unwind;
    a->x[30] = restorer;
    a->x[31] = frame_addr;
    a->exclusive_size = 0;
    a64_set_svcr(a, 0, A64_SVCR_SM | A64_SVCR_ZA);
    a->tpidr2_el0 = 0;
    if (cpu_isar_feature(aa64_bti, a)) {
        a->pstate = (a->pstate & ~A64_PSTATE_BTYPE) | (2U << 10);
    }
    cpu_env(cpu)->pc = action->handler;
    return true;
}

static bool scan_records(const uint8_t* data, size_t size, SignalRecord* records, bool extra) {
    while (size >= SHORT_RECORD) {
        uint32_t magic = ldl_le_p(data), length = ldl_le_p(data + 4);
        if (!magic) {
            return !length;
        }
        if (length < SHORT_RECORD || (length & 15) || length > size) {
            return false;
        }
        unsigned id = 0;
        while (id < RECORDS && magics[id] != magic) {
            ++id;
        }
        if (id == RECORDS || records[id].data ||
            (extra && (id == EXTRA || id == FPSIMD || id == ESR))) {
            return false;
        }
        records[id] = (SignalRecord){.data = data, .size = length};
        if (id == EXTRA && (length != EXTRA_SIZE || size - length < SHORT_RECORD ||
                            ldq_le_p(data + length))) {
            return false;
        }
        data += length;
        size -= length;
    }
    return false;
}

static void restore_sve(CPUArchState* a, const uint8_t* data, unsigned vl) {
    data += SHORT_RECORD;
    for (unsigned i = 0; i < 32; ++i, data += vl) {
        for (unsigned j = 0; j < vl / 8; ++j) {
            a->v[i][j] = ldq_le_p(data + j * 8);
        }
    }
    for (unsigned i = 0; i <= A64_FFR; ++i, data += vl / 8) {
        for (unsigned j = 0; j < vl / 8; ++j) {
            a->sve_p[i][j / 8] |= (uint64_t)data[j] << (8 * (j % 8));
        }
    }
}

static bool restore_records(CPUArchState* a, const SignalRecord* r) {
    unsigned sm = 0, vl = 0, za_bytes = 0;
    if (r[FPSIMD].size != FPSIMD_SIZE ||
        (r[ESR].size && r[ESR].size != SHORT_RECORD) ||
        (r[FPMR].size && (r[FPMR].size != SHORT_RECORD || !cpu_isar_feature(aa64_f8cvt, a))) ||
        (r[TPIDR2].size && (r[TPIDR2].size != SHORT_RECORD || !a->sme_vl))) {
        return false;
    }
    if (r[SVE].size) {
        unsigned flags = lduw_le_p(r[SVE].data + 10);
        unsigned expected = flags & 1 ? a->sme_vl : a->sve_vl;
        if (flags & ~1U || !expected || lduw_le_p(r[SVE].data + 8) != expected) {
            return false;
        }
        if (r[SVE].size > SHORT_RECORD) {
            if (r[SVE].size < sve_size(expected)) {
                return false;
            }
            vl = expected;
            sm = flags & 1;
        }
    }
    if (r[ZA].size) {
        if (!a->sme_vl || lduw_le_p(r[ZA].data + 8) != a->sme_vl) {
            return false;
        }
        if (r[ZA].size > SHORT_RECORD) {
            za_bytes = a->sme_vl * a->sme_vl;
            if (r[ZA].size < SHORT_RECORD + za_bytes) {
                return false;
            }
        }
    }
    if (r[ZT].size && (r[ZT].size != ZT_SIZE || !za_bytes || lduw_le_p(r[ZT].data + 8) != 1)) {
        return false;
    }

    a64_set_svcr(a, (sm ? A64_SVCR_SM : 0) | (za_bytes ? A64_SVCR_ZA : 0),
                 A64_SVCR_SM | A64_SVCR_ZA);
    a->fpsr = ldl_le_p(r[FPSIMD].data + 8) & A64_FPSR_WRITABLE;
    a->fpcr = ldl_le_p(r[FPSIMD].data + 12) & a64_fpcr_mask(a);
    memset(a->v, 0, sizeof(a->v));
    memset(a->sve_p, 0, sizeof(a->sve_p));
    if (vl) {
        restore_sve(a, r[SVE].data, vl);
    } else {
        for (unsigned i = 0; i < 32; ++i) {
            a->v[i][0] = ldq_le_p(r[FPSIMD].data + 16 + i * 16);
            a->v[i][1] = ldq_le_p(r[FPSIMD].data + 24 + i * 16);
        }
    }
    for (unsigned i = 0; i < za_bytes / 8; ++i) {
        a->za[i] = ldq_le_p(r[ZA].data + SHORT_RECORD + i * 8);
    }
    for (unsigned i = 0; i < 8; ++i) {
        a->zt0[i] = r[ZT].size ? ldq_le_p(r[ZT].data + SHORT_RECORD + i * 8) : 0;
    }
    a->tpidr2_el0 = r[TPIDR2].size ? ldq_le_p(r[TPIDR2].data + 8) : 0;
    a->fpmr = r[FPMR].size ? ldq_le_p(r[FPMR].data + 8) : 0;
    return true;
}

static bool restore_gcs(CPUState* cpu, const SignalRecord* record) {
    CPUArchState* a = cpu_env(cpu);
    if (!record->data) {
        return !(a->gcs_mode & 1);
    }
    if (record->size != 32 || !cpu_isar_feature(aa64_gcs, a)) {
        return false;
    }
    uint64_t mode = ldq_le_p(record->data + 16);
    uint64_t pointer = ldq_le_p(record->data + 8) & ~UINT64_C(7);
    if (mode & ~UINT64_C(7) || ((mode ^ a->gcs_mode) & cpu->runtime.user.memory->shadow_stack_locked) ||
        (mode & ~a->gcs_mode & 1)) {
        return false;
    }
    if (mode & 1) {
        void* cap = linux_user_shadow_lookup(cpu, pointer, 8);
        if (!cap || ldq_le_p(cap) != (pointer & ~UINT64_C(4095))) {
            return false;
        }
        stq_le_p(cap, 0);
        pointer += 8;
    }
    a->gcs_mode = mode;
    a->gcspr = pointer;
    return true;
}

bool linux_user_arch_sigreturn(CPUState* cpu, bool legacy) {
    CPUArchState* a = cpu_env(cpu);
    uint64_t sp = aarch64_untag_user(a->x[31]);
    ArmRtFrame frame;
    SignalRecord records[RECORDS] = {0};
    if (legacy || !cpu->runtime.user.signals || (sp & 15) || sp > UINT64_MAX - FRAME_MAX ||
        !copy_from_user(cpu, &frame, sp, sizeof(frame)) ||
        (le64_to_cpu(frame.pstate) & 31) ||
        !scan_records(frame.records, sizeof(frame.records), records, false)) {
        return false;
    }

    uint8_t* extra = NULL;
    if (records[EXTRA].data) {
        const uint8_t* record = records[EXTRA].data;
        size_t offset = (record - (const uint8_t*)&frame) + EXTRA_SIZE + SHORT_RECORD;
        uint64_t addr = ldq_le_p(record + 8);
        size_t size = ldl_le_p(record + 16);
        if (addr != sp + offset || size < SHORT_RECORD || (size & 15) ||
            size > FRAME_MAX - offset) {
            return false;
        }
        extra = malloc(size);
        if (!extra || !copy_from_user(cpu, extra, addr, size) ||
            !scan_records(extra, size, records, true)) {
            free(extra);
            return false;
        }
    }
    bool restored = restore_records(a, records) && restore_gcs(cpu, &records[GCS]);
    free(extra);
    if (!restored) {
        return false;
    }
    linux_user_restore_rt_prefix(cpu, &frame.prefix);
    for (unsigned i = 0; i < 31; ++i) {
        a->x[i] = le64_to_cpu(frame.regs[i]);
    }
    a->x[31] = le64_to_cpu(frame.sp);
    a->pstate = le64_to_cpu(frame.pstate) & (UINT64_C(0xf0000000) | A64_PSTATE_DIT | A64_PSTATE_SSBS |
                                             (cpu_isar_feature(aa64_bti, a) ? A64_PSTATE_BTYPE : 0));
    a->exclusive_size = 0;
    cpu_env(cpu)->pc = le64_to_cpu(frame.pc);
    return true;
}
