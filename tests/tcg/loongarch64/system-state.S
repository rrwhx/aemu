/* SPDX-License-Identifier: GPL-2.0-or-later */
.text
.globl _start
_start:
    move $s1,$a0
    move $s3,$zero
    li.d $s0,0x1fe001e0
    la.local $t0,exception
    csrwr $t0,0xc                   /* EENTRY */

    csrrd $a0,0x1c                 /* PWCL.PTBASE */
    andi $a0,$a0,0x1f
    bl print
    csrrd $a0,0x1e                 /* STLBPS */
    bl print

    csrwr $zero,0x1e               /* Ignore unsupported STLBPS. */
    csrrd $a0,0x1e
    bl print
    li.w $t0,0x4000000b           /* PTEWIDTH is fixed to 64 bits. */
    csrwr $t0,0x1c
    csrrd $a0,0x1c
    bl print
    li.w $t0,0x80
    li.w $t1,0x3e0
    csrxchg $t0,$t1,0x1c           /* Update only PWCL.PTWIDTH. */
    csrrd $a0,0x1c
    bl print

    li.w $t0,0x17345ca
    csrwr $t0,0x40                  /* TID */
    rdtimel.w $t0,$a0
    bl print
    rdtimeh.w $t0,$a0
    bl print
    rdtime.d $t0,$a0
    bl print
    rdtime.d $a0,$a0
    bl print

    li.w $t0,0x101
    csrwr $t0,0x41                 /* TCFG: one-shot timer */
1:
    csrrd $a0,0x5
    andi $a0,$a0,0x800
    beqz $a0,1b
    bl print
    csrrd $a0,0x41
    andi $a0,$a0,1
    bl print
    csrrd $a0,0x42
    bl print
    li.w $t0,1
    csrwr $t0,0x44                 /* TICLR */
    csrrd $a0,0x5
    andi $a0,$a0,0x800
    bl print
    csrwr $zero,0x41
    csrrd $a0,0x42
    bl print

    break 0                        /* Seed ESTAT.Ecode before the vectored IRQ. */
    li.w $t0,0x10800
    csrwr $t0,0x4                  /* ECFG.VS=1 and timer IRQ enabled. */
    li.w $t0,0xc
    csrwr $t0,0                    /* CRMD.DA and CRMD.IE */
    li.w $t0,3000001
    csrwr $t0,0x41
    move $s4,$zero
    idle 0
    move $a0,$s4
    bl print
    csrrd $a0,0x5
    bstrpick.d $a0,$a0,21,16
    bl print
    csrwr $zero,0x4
    li.w $t0,8
    csrwr $t0,0

    li.w $t0,0x4a03
    csrwr $t0,0x30                 /* SAVE0 */
    li.w $a0,0xc0
    li.w $t1,0xf0
    csrxchg $a0,$t1,0x30
    bl print
    csrrd $a0,0x30
    bl print

    li.w $a0,0x18f4
    csrwr $a0,0x3f                 /* SAVE15 */
    bl print
    li.w $a0,1
    li.w $t1,0xf
    csrxchg $a0,$t1,0x3f
    bl print
    csrrd $a0,0x3f
    bl print

    li.w $a0,0x200
    csrwr $a0,0x500                /* DBG.DCL */
    csrrd $a0,0x500
    bl print
    csrwr $zero,0x500

    li.d $a0,0x1234567887654321
    csrwr $a0,0x201                /* PERFCNTR0 */
    csrrd $a0,0x201
    bl print
    li.w $a0,0x1350
    csrwr $a0,0x21e                /* PERFCTRL15 */
    li.w $a0,4
    li.w $t1,0xf
    csrxchg $a0,$t1,0x21e
    bl print
    csrrd $a0,0x21e
    bl print
    csrrd $a0,0x21f                /* Distinct counter with reset value. */
    bl print

    invtlb 0,$zero,$zero
    li.w $t0,0xc000800             /* MTLB entry 2048, PS=12 */
    csrwr $t0,0x10                 /* TLBIDX */
    li.w $t0,0x44000
    csrwr $t0,0x11                 /* TLBEHI */
    li.w $t0,0x500003
    csrwr $t0,0x12                 /* TLBELO0 */
    li.w $t0,0x501003
    csrwr $t0,0x13                 /* TLBELO1 */
    tlbwr
    tlbsrch
    csrrd $a0,0x10
    bl print
    tlbrd
    csrrd $a0,0x12
    bl print
    csrrd $a0,0x13
    bl print
    invtlb 0,$zero,$zero
    tlbsrch
    csrrd $a0,0x10
    srli.w $a0,$a0,31
    bl print

    li.w $t0,12 | (8 << 5) | (20 << 10) | (1 << 15)
    csrwr $t0,0x1c                /* PWCL: 4 KiB PTEs and level-1 directory */
    li.w $t0,(1 << 20) | (4 << 12)
    csrwr $t0,0x89                /* TLBRBADV with nonzero indices */
    li.w $t3,0x500000
    li.d $t0,0x1111000000510000
    st.d $t0,$t3,8
    lddir $a0,$t3,1
    move $t3,$a0
    bl print

    li.d $t0,0xa001000000520383
    st.d $t0,$t3,32
    li.d $t0,0x4002000000521003
    st.d $t0,$t3,40
    ldpte $t3,0
    ldpte $t3,1
    csrrd $a0,0x8c                /* TLBRELO0 */
    bl print
    csrrd $a0,0x8d                /* TLBRELO1 */
    bl print
    csrrd $a0,0x8e                /* TLBREHI.PS */
    andi $a0,$a0,0x3f
    bl print

    li.w $t3,0x601043             /* 2 MiB page with huge-global set */
    lddir $a0,$t3,1
    move $t3,$a0
    bl print
    ldpte $t3,0
    ldpte $t3,1
    csrrd $a0,0x8c
    bl print
    csrrd $a0,0x8d
    bl print
    csrrd $a0,0x8e
    andi $a0,$a0,0x3f
    bl print

    li.w $t3,0x605043             /* Huge entry at an unconfigured level. */
    ldpte $t3,0
    csrrd $a0,0x8c
    bl print

    li.w $t3,0x500000
    csrwr $t3,0x19                /* PGDL */
    li.w $t3,0x510000
    li.w $t0,0x520003
    st.d $t0,$t3,32
    li.w $t3,0x520000
    li.d $t0,0x17178f001234abcd
    st.d $t0,$t3,0
    la.local $t0,refill
    csrwr $t0,0x88                /* TLBRENTRY */
    li.d $t1,0x8000000000000000
    ori $t0,$t1,1
    csrwr $t0,0x180               /* DMW0, PLV0 */
    la.local $t0,paged
    or $t0,$t0,$t1
    jirl $zero,$t0,0

paged:
    li.w $t0,0x10                 /* CRMD.PG=1, DA=0 */
    csrwr $t0,0
    li.w $t0,(1 << 20) | (4 << 12)
    ld.d $s8,$t0,0                /* Refill then retry this load. */
    csrrd $s6,0x8                /* BADI before an execute-inhibit fault. */
    la.local $t1,exception
    csrwr $t1,0xc
    li.w $t0,(1 << 20) | (5 << 12)
    jirl $s5,$t0,0               /* The odd page is marked NX. */
    csrrd $t1,0x8
    xor $s6,$s6,$t1
    li.w $t0,0x8
    csrwr $t0,0
    la.abs $t0,after_refill
    jirl $zero,$t0,0
after_refill:
    la.local $t0,exception
    csrwr $t0,0xc
    move $a0,$s8
    bl print
    csrrd $a0,0x89
    bl print
    move $a0,$s7
    bl print
    move $a0,$s6
    bl print

    syscall 0
    break 0
    .word 0
    la.local $s5,bounds_fault
    li.w $t0,7
    li.w $t1,1
bounds_fault:
    asrtle.d $t0,$t1
    csrrd $a0,0x7                 /* BADV records the faulting instruction. */
    xor $a0,$a0,$s5
    bl print
    cacop 0,$zero,0
    li.w $t1,1
    .irp csr,0x3,0x8,0x1b,0x20,0x21,0x22,0x23,0x42
    csrwr $t0,\csr
    csrxchg $t0,$t1,\csr
    .endr

    la.local $t0,user_mode
    csrwr $t0,0x6
    li.w $t0,3
    csrwr $t0,0x1                  /* PRMD.PPLV */
    li.w $s3,1
    ertn

user_mode:
    csrrd $t0,0x40                 /* IPE in PLV3 */
    syscall 0                      /* Request return to PLV0. */
    csrrd $a0,0                    /* CRMD.PLV after ERTN */
    andi $a0,$a0,3
    bl print

    /* The two boards pass different Linux boot protocol IDs in a0. */
    bnez $s1,qemu_poweroff
    li.d $t0,0x100d0014
    li.w $t1,0x3c00
    st.w $t1,$t0,0
1:  b 1b
qemu_poweroff:
    li.d $t0,0x100e001c
    li.w $t1,0x34
    st.b $t1,$t0,0
1:  b 1b

.balign 4096
exception:
    move $s2,$ra
    csrrd $a0,0x5                  /* ESTAT.Ecode */
    bstrpick.d $a0,$a0,21,16
    beqz $a0,timer_interrupt
    li.w $t0,6
    beq $a0,$t0,execute_inhibit
    bl print
    beqz $s3,1f
    li.w $t0,11
    bne $a0,$t0,1f
    csrwr $zero,0x1
    move $s3,$zero
1:
    csrrd $t0,0x6                  /* ERA */
    addi.d $t0,$t0,4
    csrwr $t0,0x6
    move $ra,$s2
    ertn

execute_inhibit:
    move $s7,$a0
    csrwr $s5,0x6
    ertn

timer_interrupt:
    csrrd $a0,0x5
    andi $a0,$a0,0x800
    bl print
    li.w $t0,1
    csrwr $t0,0x44
    addi.w $s4,$s4,1
    move $ra,$s2
    ertn

.org exception + (64 + 11) * 8
    move $s2,$ra
    b timer_interrupt

print:
    li.w $t0,60
1:  srl.d $t1,$a0,$t0
    andi $t1,$t1,15
    sltui $t2,$t1,10
    bnez $t2,2f
    addi.w $t1,$t1,39
2:  addi.w $t1,$t1,48
    st.b $t1,$s0,0
    addi.w $t0,$t0,-4
    bge $t0,$zero,1b
    li.w $t1,10
    st.b $t1,$s0,0
    ret

.balign 4096
refill:
    csrrd $t3,0x1b                /* PGD under a software refill */
    lddir $t3,$t3,1
    ldpte $t3,0
    ldpte $t3,1
    tlbfill
    ertn
