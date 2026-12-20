x86_64_arch := i386
x86_64_cppflags := -DTARGET_X86_64

x86_64_common_sources := $(scalar_helpers)
x86_64_cpu_sources := $(x86_insn_sources) interp/amx.c interp/apx.c interp/uintr.c
x86_64_user_sources := $(x86_user_sources)
x86_64_system_sources := $(x86_system_sources)
