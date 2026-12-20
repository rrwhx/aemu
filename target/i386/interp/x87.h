#ifndef AEMU_I386_INTERP_X87_H
#define AEMU_I386_INTERP_X87_H

#include "cpu.h"
#include "fpu/softfloat.h"

#define FPU_RC_SHIFT 10
#define FPU_RC_MASK (3 << FPU_RC_SHIFT)
#define FPU_RC_NEAR 0x000
#define FPU_RC_DOWN 0x400
#define FPU_RC_UP 0x800
#define FPU_RC_CHOP 0xc00

#define FPUS_IE (1 << 0)
#define FPUS_DE (1 << 1)
#define FPUS_ZE (1 << 2)
#define FPUS_OE (1 << 3)
#define FPUS_UE (1 << 4)
#define FPUS_PE (1 << 5)
#define FPUS_SF (1 << 6)
#define FPUS_SE (1 << 7)
#define FPUS_B (1 << 15)

#define FPUC_EM 0x3f

#define floatx80_lg2 make_floatx80(0x3ffd, 0x9a209a84fbcff799LL)
#define floatx80_lg2_d make_floatx80(0x3ffd, 0x9a209a84fbcff798LL)
#define floatx80_l2e make_floatx80(0x3fff, 0xb8aa3b295c17f0bcLL)
#define floatx80_l2e_d make_floatx80(0x3fff, 0xb8aa3b295c17f0bbLL)
#define floatx80_l2t make_floatx80(0x4000, 0xd49a784bcd1b8afeLL)
#define floatx80_l2t_u make_floatx80(0x4000, 0xd49a784bcd1b8affLL)
#define floatx80_ln2_d make_floatx80(0x3ffe, 0xb17217f7d1cf79abLL)
#define floatx80_pi_d make_floatx80(0x4000, 0xc90fdaa22168c234LL)

/* x87 uses SoftFloat's explicit 80-bit representation. MMX aliases the
 * significands in physical register order; ST(i) is relative to TOP. */
static inline unsigned fp_top(const CPUArchState* a) {
    return (a->fsw >> 11) & 7;
}

static inline void fp_set_top(CPUArchState* a, unsigned top) {
    a->fsw = (a->fsw & ~0x3800) | ((top & 7) << 11);
}

static inline void fpush(CPUArchState* a) {
    unsigned top = (fp_top(a) - 1) & 7;
    fp_set_top(a, top);
    a->fp_valid |= 1U << top;
}

static inline void fpop(CPUArchState* a) {
    unsigned top = fp_top(a);
    a->fp_valid &= ~(1U << top);
    fp_set_top(a, top + 1);
}

/* MMX and state transfers use physical indices. ST(i) is relative to TOP. */
static inline floatx80 x86_fp(const CPUArchState* a, unsigned reg) {
    return a->fp[reg];
}

static inline floatx80* x86_fp_dest(CPUArchState* a, unsigned reg) {
    return &a->fp[reg];
}

static inline unsigned st_index(const CPUArchState* a, unsigned i) {
    return (fp_top(a) + i) & 7;
}

#define ST(n) x86_fp(env, st_index(env, (n)))
#define ST_DEST(n) (*x86_fp_dest(env, st_index(env, (n))))
#define ST0 ST(0)
#define ST1 ST(1)

void x87_set_exception(CPUArchState* env, int mask);
void x87_merge_exception_flags(CPUArchState* env, int old_flags);
void x87_f2xm1(CPUArchState* env);
void x87_fcos(CPUArchState* env);
void x87_fpatan(CPUArchState* env);
void x87_fprem(CPUArchState* env);
void x87_fprem1(CPUArchState* env);
void x87_fptan(CPUArchState* env);
void x87_frndint(CPUArchState* env);
void x87_fscale(CPUArchState* env);
void x87_fsin(CPUArchState* env);
void x87_fsincos(CPUArchState* env);
void x87_fsqrt(CPUArchState* env);
void x87_fxam(CPUArchState* env);
void x87_fxtract(CPUArchState* env);
void x87_fyl2x(CPUArchState* env);
void x87_fyl2xp1(CPUArchState* env);

#endif
