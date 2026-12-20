/* AArch64 Linux entry stack, tagged addresses, atomics and synchronous faults. */
.text
.globl _start
_start:
    ldr     x0, [sp]
    cmp     x0, #1
    b.eq    check_auxv
    ldr     x0, [sp, #16]
    ldrb    w0, [x0]
    cmp     w0, #'u'
    b.eq    unallocated
    cmp     w0, #'p'
    b.eq    privileged
    cmp     w0, #'b'
    b.eq    breakpoint
    cmp     w0, #'a'
    b.eq    bad_atomic
    cmp     w0, #'i'
    b.eq    bad_pc
    cmp     w0, #'x'
    b.eq    bad_fetch
    cmp     w0, #'w'
    b.eq    bad_store
    cmp     w0, #'n'
    b.eq    bad_encoding
    cmp     w0, #'c'
    b.eq    consistent_branch
    cmp     w0, #'l'
    b.eq    lse_atomic
    cmp     w0, #'h'
    b.eq    half_arithmetic
    cmp     w0, #'t'
    b.eq    physical_counter
    cmp     w0, #'s'
    b.eq    bad_sp
    cmp     w0, #'j'
    b.eq    rewrite_code
    cmp     w0, #'r'
    b.eq    revoke_exec
    cmp     w0, #'z'
    b.eq    named_vector
    cmp     w0, #'v'
    b.eq    vector_profile
    cmp     w0, #'m'
    b.eq    streaming_mode
    b       fail

/* Return the enabled lane count after a Linux vector-length request. */
named_vector:
    ldr     x0, [sp, #24]
    ldrb    w0, [x0]
    cmp     w0, #'e'
    b.eq    check_eor3
    cmp     w0, #'f'
    b.eq    check_f64mm
    cmp     w0, #'a'
    b.eq    check_sve_aes
    cmp     w0, #'p'
    b.eq    check_counter_predicate
    cmp     w0, #'b'
    b.eq    check_bfloat_mul
    cmp     w0, #'d'
    b.eq    check_dotprod
    cmp     w0, #'r'
    b.eq    check_ssbs_register
    cmp     w0, #'x'
    b.eq    check_lse2
    cmp     w0, #'s'
    mov     x1, #16
    mov     x2, #256
    csel    x1, x1, x2, eq
    mov     x0, #50             // PR_SVE_SET_VL
    mov     x8, #167
    svc     #0
    .inst   0x2518e3e0          // ptrue p0.b
    .inst   0x25208001          // cntp x1, p0, p0.b
    cmp     x1, x0
    b.ne    fail
    b       exit
check_f64mm:
    .inst   0x64e2e420          // fmmla z0.d, z1.d, z2.d
    b       success
check_eor3:
    .inst   0x04213840          // eor3 z0.d, z0.d, z1.d, z2.d
    b       success
check_sve_aes:
    .inst   0x4522e020          // aese z0.b, z0.b, z1.b
    b       success
check_counter_predicate:
    .inst   0x25207810          // ptrue pn8.b
    b       success
check_bfloat_mul:
    .inst   0x64212803          // bfmul z3.h, z0.h, z1.h[0]
    b       success
check_dotprod:
    .inst   0x4e819420          // sdot v0.4s, v1.16b, v1.16b
    b       success
check_ssbs_register:
    mrs     x0, S3_3_C4_C2_6     // SSBS
    msr     S3_3_C4_C2_6, x0
    b       success
check_lse2:
    sub     sp, sp, #16
    stp     xzr, xzr, [sp]
    add     x1, sp, #1
    ldxr    x2, [x1]
    mov     x3, #75
    stxr    w4, x3, [x1]
    cbnz    w4, fail
    ldar    x2, [x1]
    cmp     x2, x3
    b.ne    fail
    b       success

/* Encode the scalable vector probes for assemblers that predate SME2. */
vector_profile:
    ldr     x0, [sp]
    add     x0, sp, x0, lsl #3
    add     x0, x0, #16
1:  ldr     x1, [x0], #8
    cbnz    x1, 1b
    mov     x9, #0
    mov     x10, #0
2:  ldp     x1, x2, [x0], #16
    cmp     x1, #16             // AT_HWCAP
    csel    x9, x2, x9, eq
    cmp     x1, #26             // AT_HWCAP2
    csel    x10, x2, x10, eq
    cbnz    x1, 2b

    sub     sp, sp, #80
    stp     x9, x10, [sp]
    mrs     x0, S3_0_C0_C4_0    // ID_AA64PFR0_EL1
    mrs     x1, S3_0_C0_C4_1    // ID_AA64PFR1_EL1
    stp     x0, x1, [sp, #16]
    mrs     x0, S3_0_C0_C4_4    // ID_AA64ZFR0_EL1
    mrs     x1, S3_0_C0_C4_5    // ID_AA64SMFR0_EL1
    stp     x0, x1, [sp, #32]

    mov     x8, #167            // prctl
    mov     x0, #51             // PR_SVE_GET_VL
    svc     #0
    mov     x1, #0
    tbnz    x0, #63, 3f
    .inst   0x0420e3e1         // cntb x1
3:  stp     x0, x1, [sp, #48]
    mov     x8, #167
    mov     x0, #64             // PR_SME_GET_VL
    svc     #0
    mov     x1, #0
    tbnz    x0, #63, 4f
    .inst   0x04bf5821         // rdsvl x1, #1
4:  stp     x0, x1, [sp, #64]

    mov     x0, #1
    mov     x1, sp
    mov     x2, #80
    mov     x8, #64             // write
    svc     #0
    cmp     x0, #80
    b.ne    fail
    b       success

streaming_mode:
    ldr     x0, [sp, #24]
    ldrb    w0, [x0]
    cmp     w0, #'d'
    b.eq    ordinary_sve
    cmp     w0, #'a'
    b.eq    streaming_simd
    .inst   0xd503437f         // smstart sm
    cmp     w0, #'f'
    b.eq    streaming_ffr
    cmp     w0, #'g'
    b.eq    streaming_gather
    cmp     w0, #'b'
    b.eq    streaming_bfscale
    cmp     w0, #'n'
    b.eq    streaming_bfadd
    cmp     w0, #'i'
    b.eq    streaming_bfmul_indexed
    cmp     w0, #'u'
    b.eq    streaming_umov_lane
    cmp     w0, #'k'
    b.eq    streaming_crypto
    cmp     w0, #'h'
    b.eq    streaming_sm4
    cmp     w0, #'s'
    b.ne    fail
    fmov    d0, #2.0
    fadd    d1, d0, d0
    fcmp    d1, #0.0
    b.le    fail
    .inst   0x2598e3e0         // ptrue p0.s
    .inst   0x04a14000         // index z0.s, #0, #1
    umov    w11, v0.b[0]
    cbnz    w11, fail
    .inst   0x04a0b801         // fexpa z1.s, z0.s
    .inst   0x4581b003         // bext z3.s, z0.s, z1.s
    .inst   0xd503457f         // smstart za
    .inst   0xc1621c00         // bfmla za.h[w8, 0, vgx2], {z0.h-z1.h}, z2.h
    .inst   0x0420e3e0         // cntb x0
    cmp     x0, #32
    b.ne    fail
    .inst   0xd503427f         // smstop sm
    b       success
ordinary_sve:
    .inst   0x0420e3e0         // cntb x0
    cmp     x0, #64
    b.ne    fail
    b       success
streaming_crypto:
    .inst   0x4522e020         // aese z0.b, z0.b, z1.b
    .inst   0x452fe860         // aesemc {z0.b-z3.b}, {z0.b-z3.b}, z3.q[1]
    .inst   0x4520f441         // rax1 z1.d, z2.d, z0.d
    b       success
streaming_sm4:
    .inst   0x4523e020         // sm4e z0.s, z0.s, z1.s
    b       success
streaming_simd:
    bl      simd_add            // Populate the decode cache in normal mode.
    .inst   0xd503437f         // smstart sm
    bl      simd_add
    b       success
simd_add:
    add     v0.4s, v0.4s, v0.4s
    ret
streaming_ffr:
    .inst   0x252c9000         // setffr
    b       success
streaming_gather:
    .inst   0x2518e400         // pfalse p0.b
    .inst   0x852040a1         // ld1w z1.s, p0/z, [x5, z0.s, uxtw #2]
    b       success
streaming_bfscale:
    .inst   0x2558e3e0         // ptrue p0.h
    .inst   0x65098020         // bfscale z0.h, p0/m, z0.h, z1.h
    b       success
streaming_bfadd:
    .inst   0x2558e3e0         // ptrue p0.h
    .inst   0x65008020         // bfadd z0.h, p0/m, z0.h, z1.h
    b       success
streaming_bfmul_indexed:
    .inst   0x64212803         // bfmul z3.h, z0.h, z1.h[0]
    b       success
streaming_umov_lane:
    umov    w11, v0.b[1]
    b       success

rewrite_code:
    mov     w19, #0
    b       check_code
revoke_exec:
    mov     w19, #1
check_code:
    adr     x20, code_page
    mov     x0, x20
    mov     x1, #4096
    mov     x2, #7              // PROT_READ | PROT_WRITE | PROT_EXEC
    mov     x8, #226            // mprotect
    svc     #0
    cbnz    x0, fail
    blr     x20
    cmp     x0, #1
    b.ne    fail
    ldr     w1, replacement
    str     w1, [x20]
    dc      cvau, x20
    dsb     ish
    ic      ivau, x20
    dsb     ish
    isb
    blr     x20
    cmp     x0, #2
    b.ne    fail
    cbz     w19, code_ok
    mov     x0, x20
    mov     x1, #4096
    mov     x2, #3              // Remove execute permission after a cache hit.
    mov     x8, #226
    svc     #0
    cbnz    x0, fail
    blr     x20
    b       fail
replacement:
    mov     x0, #2
code_ok:
    mov     x0, #0
    b       exit
unallocated:
    .inst   0
privileged:
    mrs     x1, ttbr0_el1
    b       fail
breakpoint:
    brk     #0x1234
bad_atomic:
    add     x1, sp, #1
    ldxr    x2, [x1]
    b       fail
bad_pc:
    adr     x1, _start
    add     x1, x1, #1
    br      x1
bad_fetch:
    br      xzr
bad_store:
    mov     x1, #16
    str     x1, [x1]
    b       fail
bad_encoding:
    .inst   0x1300fc00  // SBFM W: reserved high bit of imms.
    b       fail
consistent_branch:
    .inst   0x54000030  // BC.EQ .+4 requires FEAT_HBC.
    b       fail
lse_atomic:
    .inst   0xc8a27fe3  // CAS X2,X3,[SP] requires FEAT_LSE.
    b       fail
half_arithmetic:
    .inst   0x4e421420  // FADD V0.8H,V1.8H,V2.8H requires FEAT_FP16.
    b       fail
physical_counter:
    mrs     x0, cntpct_el0
    b       fail
bad_sp:
    sub     sp,sp,#8
    ldr     x0,[sp]
    b       fail
check_auxv:
    mov     x30, #0x1234
    .inst   0xd503233f  // PACIASP falls through to HINT on Armv8.0-A.
    mov     x1, #0x1234
    cmp     x30, x1
    b.ne    fail
    add     x0, sp, #24
1:  ldr     x1, [x0], #8
    cbnz    x1, 1b
2:  ldp     x1, x2, [x0], #16
    cbz     x1, fail
    cmp     x1, #16             // AT_HWCAP
    b.ne    2b
    and     x2, x2, #3          // FP and AdvSIMD
    cmp     x2, #3
    b.ne    fail
    mov     x0,#-1
    msr     fpcr,x0
    msr     fpsr,x0
    mrs     x1,fpcr
    mov     w2,#0x07f70000
    cmp     x1,x2
    b.ne    fail
    mrs     x1,fpsr
    mov     w2,#0x009f
    movk    w2,#0xf800,lsl #16
    cmp     x1,x2
    b.ne    fail
    mov     w2,#0x9f00
    msr     fpcr,x2
    mrs     x1,fpcr
    cbnz    x1,fail            // IDE|IXE|UFE|OFE|DZE|IOE are RAZ/WI
    msr     fpsr,xzr
    fmov    d0,#1.0
    fmov    d1,xzr
    fdiv    d0,d0,d1
    mrs     x1,fpsr
    cmp     x1,#2               // Div-by-zero is cumulative, nontrapping
    b.ne    fail
    msr     fpsr,xzr
    mrs     x6,tpidr_el0
    mov     x1,#123
    msr     tpidr_el0,x1
    mrs     x2,tpidr_el0
    msr     tpidr_el0,x6
    cmp     x1,x2
    b.ne    fail
    mrs     x1,cntfrq_el0
    cbz     x1,fail
    mrs     x1,cntvct_el0
    isb
    mrs     x2,cntvct_el0
    cmp     x2,x1
    b.lo    fail
    sub     sp, sp, #128
    mov     x9, sp
    movk    x9, #0xbc00, lsl #48
    mov     x2, #0xcafe
    str     x2, [x9, #8]
    ldr     x3, [sp, #8]
    cmp     x2, x3
    b.ne    fail
    adr     x1, tagged_dest
    movk    x1, #0xfa00, lsl #48
    br      x1
tagged_dest:
    adr     x2, tagged_dest
    lsr     x2, x2, #56
    cbnz    x2, fail
    mov     x0, sp
    ldxr    x1, [x0]
    stxr    w5, x3, [x0]
    cbnz    w5, fail
    ldxr    x1, [x0]
    clrex
    stxr    w5, x3, [x0]
    cbz     w5, fail
    ldaxp   x1, x2, [x0]
    stlxp   w5, x2, x1, [x0]
    cbnz    w5, fail
    ldarb   w1, [x0]
    stlrh   w1, [x0]
    dc      cvau, x0
    dsb     ish
    ic      ivau, x0
    dsb     ish
    isb
success:
    mov     x0, #0
    b       exit
fail:
    mov     x0, #1
exit:
    mov     x8, #93
    svc     #0

.data
.balign 4096
code_page:
    mov     x0, #1
    ret
