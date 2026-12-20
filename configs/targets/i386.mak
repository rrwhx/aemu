i386_arch := i386
i386_cppflags := -DTARGET_I386

i386_common_sources := $(scalar_helpers)
i386_cpu_sources := $(x86_insn_sources)
i386_user_sources := $(x86_user_sources) linux-user/i386/vm86.c
i386_system_sources := $(x86_system_sources)
