# Both PC targets share the same instruction and board implementation.
x86_insn_sources := interp/decode-0f.c interp/decode-vex.c interp/simd-evex.c interp/scalar-extensions.c \
                    interp/system-insns.c interp/locked-insns.c interp/mpx.c interp/cet.c \
                    interp/sse2.c interp/sse2-fp.c interp/sse2-int.c interp/simd-extra.c interp/3dnow.c \
                    interp/x87.c interp/x87-math.c interp/xstate.c
x86_user_sources := linux-user/i386/ioport.c linux-user/i386/signal.c linux-user/i386/syscall.c
x86_system_sources := hw/i386/boot.c hw/i386/pc.c hw/i386/acpi.c hw/char/serial.c \
                      hw/intc/i8259.c hw/intc/apic.c hw/intc/ioapic.c \
                      hw/timer/i8254.c hw/rtc/mc146818.c target/i386/interp/mmu.c
