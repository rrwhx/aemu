/* Two emulator processes may share data and naturally aligned instructions. */
    .option norvc
    .text
map_shared:
    li a0, 0
    li a1, 4096
    li a2, 7
    li a3, 1
    li a4, SHARED_FD
    li a5, 0
    li a7, 222
    ecall
    bltz a0, fail
    mv s0, a0
    ret

    .globl increment
increment:
    call map_shared
    li t0, 100000
    li t1, 1
1:  amoadd.w.aqrl zero, t1, (s0)
    addi t0, t0, -1
    bnez t0, 1b
    j pass

    .globl publish
publish:
    call map_shared
    li s1, 500000
    li s2, 0x00100513               /* addi a0, zero, 1 */
    li s3, 0x00202513               /* slti a0, zero, 2 */
1:  amoswap.w zero, s2, (s0)
    amoswap.w zero, s3, (s0)
    addi s1, s1, -1
    bnez s1, 1b
    j pass

    .globl execute
execute:
    call map_shared
    li s1, 500000
    li s2, 1
1:  fence.i
    jalr ra, s0
    bne a0, s2, fail               /* a torn instruction could return 2 */
    addi s1, s1, -1
    bnez s1, 1b
pass:
    li a0, 0
    j done
fail:
    li a0, 1
done:
    li a7, 93
    ecall
