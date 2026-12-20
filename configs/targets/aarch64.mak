aarch64_arch := arm
aarch64_cppflags := -DTARGET_AARCH64

arm_handlers := interp/fp-insns.c interp/fp-extension-insns.c interp/vector-insns.c \
                interp/extension-insns.c interp/crypto-insns.c interp/atomic-insns.c \
                interp/mops-insns.c interp/pauth.c interp/insn-stubs.c
aarch64_common_sources := $(scalar_helpers)
aarch64_cpu_sources := interp/estimate.c interp/sve.c interp/sme.c $(arm_handlers)
aarch64_user_sources := linux-user/aarch64/signal.c linux-user/aarch64/syscall.c target/arm/interp/gcs.c
aarch64_system_sources := target/arm/interp/mmu.c hw/char/pl011.c hw/intc/arm-gicv2.c
aarch64_board_source := hw/arm/virt.c
aarch64_board_dts := hw/arm/virt.dts

aarch64_decoders := a64 sve sme sme_fa64
aarch64_decode_a64_inputs := a64.decode
aarch64_decode_a64_flags := --static-decode=decode_a64
aarch64_decode_a64_trans_flags := --no-cache
aarch64_decoder_header_sources := $(interpreter) $(arm_handlers) interp/sve.c interp/sme.c interp/gcs.c
aarch64_decode_sve_inputs := sve.decode
aarch64_decode_sve_flags := --static-decode=decode_sve
aarch64_decode_sve_source := interp/sve.c
aarch64_decode_sme_inputs := sme.decode
aarch64_decode_sme_flags := --static-decode=decode_sme
aarch64_decode_sme_source := interp/sme.c
aarch64_decode_sme_fa64_inputs := sme-fa64.decode
aarch64_decode_sme_fa64_flags := --static-decode=decode_sme_fa64
aarch64_decode_sme_fa64_source := interp/sme.c
