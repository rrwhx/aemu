riscv64_arch := riscv
riscv64_cppflags := -DTARGET_RISCV64

riscv_handlers := interp/scalar-insns.c interp/fp-insns.c interp/atomic-insns.c \
                  interp/crypto-insns.c interp/compressed-insns.c
riscv_vector_sources := interp/vector_helper.c interp/vector-arith.c interp/vector-crypto.c
riscv64_common_sources := $(gvec_sources) util/isa-crypto.c util/host-atomic.c
riscv64_cpu_sources := cpu.c cpu_helper.c csr.c $(riscv_handlers) interp/memory.c \
                       interp/fpu_helper.c interp/op_helper.c $(riscv_vector_sources) \
                       interp/vector-checks.c interp/vector_internals.c
riscv64_user_sources := linux-user/riscv/hwprobe.c linux-user/riscv/signal.c linux-user/riscv/syscall.c
riscv64_system_sources := hw/char/serial.c target/riscv/pmp.c hw/intc/riscv-plic.c hw/intc/riscv-clint.c \
                          hw/intc/riscv-imsic.c hw/intc/riscv-aplic.c
riscv64_board_source := hw/riscv/spike.c
riscv64_board_dts := hw/riscv/spike.dts

# The vector helpers access the register group at multiple widths and use
# wrapping signed arithmetic.
riscv64_sources_with_cflags := $(addprefix target/riscv/,$(riscv_vector_sources))
$(foreach src,$(riscv64_sources_with_cflags),\
    $(eval riscv64_cflags_$(src) := -fno-strict-aliasing -fwrapv))

riscv64_decoders := rv16 rv32
riscv64_decode_rv16_trans_flags := --pc-handlers=beq,bne,jal,jalr,cm_popret,cm_popretz,cm_jalt
riscv64_decode_rv16_inputs := insn16.decode
riscv64_decode_rv16_flags := --static-decode=decode_insn16 --insnwidth=16
riscv64_decode_rv32_trans_flags := --pc-handlers=beq,bne,blt,bge,bltu,bgeu,jal,jalr,sret,mret,ecall
riscv64_decode_rv32_inputs := insn32.decode
riscv64_decode_rv32_flags := --static-decode=decode_insn32 --insnwidth=32
riscv64_decoder_header_sources := $(interpreter) $(riscv_handlers)
