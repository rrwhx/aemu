/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "insns.h"

/* Decode only the bytes. The replay cache must recheck the execution mode. */
X86Vex x86_decode_vex(DisasContext* ctx, unsigned lead, unsigned second, unsigned control,
                      unsigned opcode) {
    bool long_mode = cpu_env(ctx->cpu)->long_mode;
    unsigned rex = (~second >> 5) & (lead == 0xc4 ? 7 : 4);
    X86Vex vex = {
        .map = lead == 0xc4 ? second & 31 : 1,
        .wide = lead == 0xc4 && (control & 0x80),
        .vvvv = (~control >> 3) & (long_mode ? 15 : 7),
        .vector256 = control & 4,
        .prefix = control & 3,
        .opcode = opcode,
    };
    ctx->rex = 0x40 | (long_mode ? rex | (vex.wide ? 8 : 0) : 0);
    return vex;
}

void x86_execute_vex(DisasContext* ctx, unsigned lead) {
    CPUArchState* a = cpu_env(ctx->cpu);
    unsigned second = x86_fetch(ctx, 1);

    /* In 16/32-bit modes LES/LDS use the memory ModR/M encodings of C4/C5. */
    if (!a->long_mode && second < 0xc0) {
        x86_load_far_pointer(ctx, x86_decode_modrm_byte(ctx, second),
                             lead == 0xc4 ? S_ES : S_DS);
        return;
    }
    if (!x86_vex_prefix_allowed(ctx)) {
        x86_undefined_instruction(ctx->cpu);
    }
    x86_check_vex_mode(ctx->cpu);
    unsigned control = lead == 0xc4 ? x86_fetch(ctx, 1) : second;
    X86Vex vex = x86_decode_vex(ctx, lead, second, control, x86_fetch(ctx, 1));

#ifdef TARGET_X86_64
    if (vex.map == 7 && vex.opcode == 0xf8 && vex.prefix >= X86_PREFIX_F3) {
        if (vex.wide || vex.vvvv || vex.vector256) {
            x86_undefined_instruction(ctx->cpu);
        }
        x86_execute_user_msr(ctx, vex.prefix, true);
        return;
    }
    if (x86_execute_amx(ctx, &vex, false)) {
        return;
    }
    if (x86_execute_cmpccxadd(ctx, &vex)) {
        return;
    }
#endif
    if (vex.map < 1 || vex.map > 3 ||
        (!x86_execute_bmi(ctx, &vex) && !x86_execute_opmask(ctx, &vex) &&
         !x86_execute_vex_simd(ctx, &vex))) {
        x86_undefined_instruction(ctx->cpu);
    }
}
