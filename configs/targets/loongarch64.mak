loongarch64_arch := loongarch
loongarch64_cppflags := -DTARGET_LOONGARCH64

loongarch64_ref_source := accel/difftest/difftest.c
loongarch64_monitor_sources := monitor/loongarch.c
loongarch_handlers := interp/memory-insns.c interp/system-insns.c interp/fp-insns.c interp/vector-insns.c
loongarch64_cpu_sources := cpu.c $(loongarch_handlers) interp/fpu_helper.c \
                           interp/vec_helper.c interp/lbt_helper.c
loongarch64_common_sources := $(gvec_sources) util/crc32.c
loongarch64_user_sources := linux-user/loongarch64/signal.c util/host-atomic.c
loongarch64_system_sources := hw/char/serial.c target/loongarch/cpu_helper.c target/loongarch/interp/tlb_helper.c \
                               hw/intc/loongarch-pch.c
loongarch64_board_source := hw/loongarch/virt.c
loongarch64_board_dts := hw/loongarch/virt.dts

loongarch64_decoders := insns
loongarch64_decode_insns_trans_flags := --pc-handlers=beqz,bnez,bceqz,bcnez,jirl,b,bl,beq,bne,blt,bge,bltu,bgeu,jiscr0,jiscr1,syscall,ertn
loongarch64_decode_insns_inputs := insns.decode insns-extra.decode
loongarch64_decode_insns_name := la
loongarch64_decoder_header_sources := $(interpreter) $(loongarch_handlers)
