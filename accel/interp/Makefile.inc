# Guest descriptions supply sources and options. All products share this graph.
CFLAGS ?= -g $(optimization)
interpreter := interp/interpreter.c
linux_user_sources := linux-user/elfload.c linux-user/mmap.c linux-user/start.c linux-user/interp.c \
                      linux-user/syscall.c linux-user/proc.c linux-user/uaccess.c linux-user/signal.c \
                      linux-user/guest-syscall.c linux-user/syscall-struct.c \
                      linux-user/syscall-wait.c linux-user/syscall-socket.c

# Target files select ISA helpers and board peripherals. The run loop,
# memory access, CPU initialization and Linux entry paths are shared.
scalar_helpers := util/isa-crypto.c util/crc32.c util/host-atomic.c
gvec_sources := util/host-utils.c util/int128.c accel/tcg/tcg-runtime-gvec.c accel/tcg/tcg-op-gvec.c
include target/i386/Makefile.inc
include $(addprefix configs/targets/,$(addsuffix .mak,$(architectures)))

host_cflags := $(strip -std=gnu11 $(warning_flags) $(CFLAGS) $(native_flags))

# Feature headers are ordinary dependencies only for translation units that
# read them. Order-only prerequisites make them available on a first build.
config_dir := $(common_objdir)/config
hash := \#
stat_header := $(if $(filter 1,$(STAT)),$(hash)define CONFIG_STAT 1,/* statistics disabled */)
plugin_header := $(if $(filter 1,$(PLUGIN)),$(hash)define CONFIG_PLUGIN 1,/* plugins disabled */)
feature_headers := $(config_dir)/config-aemu-stat.h $(config_dir)/config-aemu-plugin.h
$(eval $(call track_build_settings,$(config_dir)/config-aemu-stat.h,stat_header))
$(eval $(call track_build_settings,$(config_dir)/config-aemu-plugin.h,plugin_header))

interpreter_sources := fpu/softfloat.c accel/interp/exec-loop.c accel/interp/exec-stats.c accel/interp/control.c \
                       accel/interp/registers.c accel/interp/cpu-life.c accel/interp/cpu-model.c \
                       accel/interp/exec-events.c accel/interp/memory-access.c \
                       util/emu-options.c util/guest-elf.c util/pread.c hw/core/clock.c \
                       $(core_hw_sources)

# These sources use the host configuration and can also link into aemu_ref.so.
host_pic_sources := $(gvec_sources) \
                    $(machine_sources) $(board_host_sources) fpu/softfloat.c \
                    hw/core/clock.c $(core_hw_sources) \
                    util/pread.c util/guest-elf.c util/device-options.c \
                    $(scalar_helpers)
# Statistics use different declarations under CONFIG_DIFF.
host_sources := $(host_pic_sources) accel/interp/exec-stats.c

user_cppflags := -DCONFIG_USER_ONLY=1
diff_cppflags := -DCONFIG_DIFF
pic_cflags := -fPIC
user_cflags := $(pic_cflags)
system_cflags := $(pic_cflags)
diff_cflags := $(pic_cflags)
common_cppflags := $(CPPFLAGS) -I. -Iinclude -iquote $(config_dir)
common_pic_guard := -include include/exec/poison-shared.h
common_pic_settings := $(common_pic_guard) $(pic_cflags)
include hw/accel/wormhole/Makefile.inc
diff_ldflags := -shared -fPIC -Wl,--no-undefined

# Reserve the usual guest ELF load range when the host is LoongArch.
# Only Linux-user executables use fixed guest virtual mappings.
ifeq ($(host_machine),loongarch64-linux-gnu)
user_linker_script := scripts/ldscripts/loongarch64.lds
endif

ifeq ($(PLUGIN),1)
interp_plugin_sources := accel/interp/plugin.c
user_libs += -ldl
system_libs += -ldl
endif

define configure_guest
$(1)_target_dir := target/$($(1)_arch)
$(1)_objdir := $(build_prefix)obj/$(1)
$(1)_generated := $$($(1)_objdir)/generated
$(1)_modes := user system $(if $($(1)_ref_source),diff)
$(1)_user_bin := $(build_prefix)aemu-$(1)
$(1)_system_bin := $(build_prefix)aemu-system-$(1)
$(1)_diff_bin := $(if $($(1)_ref_source),$(build_prefix)aemu_ref.so)

$(1)_sources := $($(1)_common_sources) \
                $(interpreter_sources) $(addprefix target/$($(1)_arch)/,$($(1)_cpu_sources) $(interpreter) target.c debug.c)
$(1)_base_system_sources := $($(1)_system_sources) \
                           $(machine_sources) system/boot-elf.c migration/checkpoint.c \
                           target/$($(1)_arch)/checkpoint.c \
                           $(if $($(1)_board_dts),$($(1)_board_source) system/boot.c hw/core/boot.c) \
                           $$($(1)_sources)
$(1)_main_sources := util/emu-main.c accel/interp/frontend.c accel/interp/inspect.c \
                      monitor/monitor.c $($(1)_monitor_sources)
$(1)_user_sources := $(linux_user_sources) fpu/interp-float.c \
                     $($(1)_user_sources) $$($(1)_sources) $(interp_plugin_sources) $$($(1)_main_sources)
$(1)_system_sources := $$($(1)_base_system_sources) $(interp_plugin_sources) $$($(1)_main_sources) util/device-options.c
$(1)_diff_sources := $$($(1)_base_system_sources) $($(1)_ref_source)

$(1)_target_cppflags := -I. -I$$($(1)_target_dir) -Iinclude -I$$($(1)_generated) $($(1)_cppflags) -iquote $(config_dir)
$(1)_system_libs := $(if $($(1)_board_dts),-lfdt) $(slirp_libs) -lz $(zstd_libs)
$(1)_diff_libs := $$($(1)_system_libs)
endef

$(foreach cpu,$(architectures),$(eval $(call configure_guest,$(cpu))))

# Choose the object by source and compile context. An explicit guest-specific
# override keeps that source in the guest's object directory.
guest_host_sources = $(filter-out $($(1)_sources_with_cflags),\
    $(if $(filter diff,$(2)),$(host_pic_sources),$(host_sources)))
source_objdir = $(if $(filter $(3),$(call guest_host_sources,$(1),$(2))),$(common_objdir),$($(1)_objdir)/$(2))
product_objects = $(foreach src,$($(1)_$(2)_sources),$(strip $(call source_objdir,$(1),$(2),$(src)))/$(src:.c=.o))

define configure_product
$(1)_$(2)_objdir := $($(1)_objdir)/$(2)
$(1)_$(2)_objects := $(call product_objects,$(1),$(2)) $(if $(filter system diff,$(2)),$(wh_objects))
$(1)_$(2)_compile_objs := $$(filter $$($(1)_$(2)_objdir)/%,$$($(1)_$(2)_objects))
$(1)_$(2)_compile_flags := $(CPPFLAGS) $($(1)_target_cppflags) $($(2)_cppflags) $($(1)_$(2)_cppflags) $(host_cflags)
$(1)_$(2)_mode_cflags := $($(2)_cflags)
$(1)_$(2)_sources_with_cflags := $($(1)_sources_with_cflags)
$(1)_$(2)_linker_script := $(if $(filter-out i386,$(1)),$($(2)_linker_script))
$(1)_$(2)_link_flags := $(LDFLAGS) $($(1)_ldflags) $($(2)_ldflags) \
                         $$(addprefix -T,$$($(1)_$(2)_linker_script))
$(1)_$(2)_link_libs := $(LDLIBS) $($(1)_libs) $($(1)_$(2)_libs) $($(2)_libs) -lm
$(1)_$(2)_plugin_deps := $(if $(and $(filter 1,$(PLUGIN)),$(filter user system,$(2))),plugins)
endef

$(foreach cpu,$(architectures),\
    $(foreach mode,$($(cpu)_modes),$(eval $(call configure_product,$(cpu),$(mode)))))
products := $(foreach cpu,$(architectures),$(addprefix $(cpu)_,$($(cpu)_modes)))

define configure_core_library
$(1)_$(2)_core_objdir := $($(1)_objdir)/$(2)-core
$(1)_$(2)_core_bin := $(build_prefix)libaemu-$(2)-$(1).so
$(1)_$(2)_compile_objs += $($(1)_$(2)_objdir)/accel/interp/core-library.o
$(1)_$(2)_core_objects := $(filter-out $(addprefix %/,$($(1)_main_sources:.c=.o)),$($(1)_$(2)_objects)) \
                          $($(1)_$(2)_objdir)/accel/interp/core-library.o
$(1)_$(2)_core_linker_script := scripts/ldscripts/aemu-core.map
$(1)_$(2)_core_link_flags := $(LDFLAGS) $($(1)_ldflags) $(diff_ldflags) -Wl,--version-script=scripts/ldscripts/aemu-core.map
$(1)_$(2)_core_link_libs := $($(1)_$(2)_link_libs)
endef

$(foreach cpu,$(architectures),\
    $(foreach mode,user system,$(eval $(call configure_core_library,$(cpu),$(mode)))))
core_libraries := $(foreach cpu,$(architectures),$(cpu)_user_core $(cpu)_system_core)

common_compile_objs := $(addprefix $(common_objdir)/,$(host_sources:.c=.o))
common_host_flags := $(common_cppflags) $(host_cflags)
common_compile_flags := -include include/exec/poison-target.h $(common_host_flags)
common_sources_with_cflags := $(host_sources)
common_mode_neutral_objects := $(addprefix $(common_objdir)/,$(host_pic_sources:.c=.o))
compile_groups := common $(products)

define build_objects
$(1)_compile_settings := CC=$(CC) FLAGS=[$($(1)_compile_flags) $($(1)_mode_cflags)] \
                         SOURCES_WITH_CFLAGS=[$($(1)_sources_with_cflags)]
$($(1)_compile_objs): private compile_flags := $($(1)_compile_flags)
$($(1)_compile_objs): private mode_cflags := $($(1)_mode_cflags)
$($(1)_compile_objs): $($(1)_objdir)/%.o: %.c $($(1)_objdir)/compile.flags | $(feature_headers)
	@mkdir -p $$(@D)
	$(CC) $$(compile_flags) $$(object_cflags) $$(mode_cflags) -MD -MP -c -o $$@ $$<
endef

$(foreach group,$(compile_groups),\
    $(eval $(call build_objects,$(group)))\
    $(eval $(call track_build_settings,$($(group)_objdir)/compile.flags,$(group)_compile_settings)))

$(common_mode_neutral_objects): private compile_flags := $(common_pic_guard) $(common_host_flags)
$(common_compile_objs): private object_cflags := $(pic_cflags)
$(common_compile_objs): $(common_objdir)/pic.flags
$(eval $(call track_build_settings,$(common_objdir)/pic.flags,common_pic_settings))

$(common_objdir)/net/slirp.o: private object_cflags := $(pic_cflags) $(slirp_flags)
$(common_objdir)/net/slirp.o: $(common_objdir)/slirp.flags
$(eval $(call track_build_settings,$(common_objdir)/slirp.flags,slirp_flags))

$(common_objdir)/block/qcow2.o: private object_cflags := $(pic_cflags) $(zstd_flags)
$(common_objdir)/block/qcow2.o: $(common_objdir)/zstd.flags
$(eval $(call track_build_settings,$(common_objdir)/zstd.flags,zstd_flags))

define link_product
$(1)_link_settings := CC=$(CC) OBJECTS=[$($(1)_objects)] \
    LDFLAGS=[$($(1)_link_flags)] LDLIBS=[$($(1)_link_libs)] SCRIPT=[$($(1)_linker_script)]
$($(1)_bin): private link_flags := $($(1)_link_flags)
$($(1)_bin): private link_libs := $($(1)_link_libs)
$($(1)_bin): $($(1)_objects) $($(1)_objdir)/link.flags $($(1)_linker_script) | $($(1)_plugin_deps)
	$(CC) -o $$@ $$(filter %.o,$$^) $$(link_flags) $$(link_libs)
endef

$(foreach product,$(products) $(core_libraries),\
    $(eval $(call link_product,$(product)))\
    $(eval $(call track_build_settings,$($(product)_objdir)/link.flags,$(product)_link_settings)))

guest_compile_objects = $(foreach mode,$($(1)_modes),$($(1)_$(mode)_compile_objs))

define source_cflags
$(filter %/$(2:.c=.o),$(call guest_compile_objects,$(1))): private object_cflags := $($(1)_cflags_$(2))
$(filter %/$(2:.c=.o),$(call guest_compile_objects,$(1))): $($(1)_objdir)/flags/$(2:.c=.flags)
endef

$(foreach cpu,$(architectures),\
    $(foreach src,$($(cpu)_sources_with_cflags),\
        $(eval $(call source_cflags,$(cpu),$(src)))\
        $(eval $(call track_build_settings,$($(cpu)_objdir)/flags/$(src:.c=.flags),$(cpu)_cflags_$(src)))))

define build_syscall_table
$(addprefix $($(1)_user_objdir)/linux-user/,syscall.o syscall-socket.o): $($(1)_generated)/linux-syscall-table.h
$($(1)_generated)/linux-syscall-table.h: linux-user/syscall.tbl scripts/gen-linux-syscalls.py
	@mkdir -p $$(@D)
	$(PYTHON) scripts/gen-linux-syscalls.py $$< --arch $(1) > $$@.tmp
	mv $$@.tmp $$@
endef
$(foreach cpu,$(architectures),$(eval $(call build_syscall_table,$(cpu))))

# Decodetree input order and options are part of the generated files' dependencies.
decoder_name = $(or $($(1)_decode_$(2)_name),$(2))
decoder_inputs = $(addprefix $($(1)_target_dir)/,$($(1)_decode_$(2)_inputs))
raw_decoder = $($(1)_generated)/decode-$(2).c.inc
interp_decoder = $($(1)_generated)/trans_$(call decoder_name,$(1),$(2))
decoder_outputs = $(foreach dec,$($(1)_decoders),\
                  $(if $($(1)_decode_$(dec)_source),,$(call interp_decoder,$(1),$(dec))$(2)))

define build_decoder
$(1)_decode_$(2)_settings := PYTHON=$(PYTHON) INPUTS=[$(call decoder_inputs,$(1),$(2))] \
    FLAGS=[$($(1)_decode_$(2)_flags)] TRANS_FLAGS=[$($(1)_decode_$(2)_trans_flags)]
$(call raw_decoder,$(1),$(2)): scripts/decodetree.py $(call decoder_inputs,$(1),$(2)) \
                              $($(1)_generated)/decode-$(2).flags
	@mkdir -p $$(@D)
	$(PYTHON) $$< $($(1)_decode_$(2)_flags) $(call decoder_inputs,$(1),$(2)) -o $$@.tmp
	mv $$@.tmp $$@

ifneq ($($(1)_decode_$(2)_source),)
$(filter %/$($(1)_target_dir)/$($(1)_decode_$(2)_source:.c=.o),\
         $(call guest_compile_objects,$(1))): $(call raw_decoder,$(1),$(2))
else
$(call interp_decoder,$(1),$(2)).c.inc: scripts/gen-interp-decoder.py $(call raw_decoder,$(1),$(2))
	$(PYTHON) $$< --part body $($(1)_decode_$(2)_trans_flags) $$(word 2,$$^) > $$@.tmp
	mv $$@.tmp $$@

$(call interp_decoder,$(1),$(2)).h: scripts/gen-interp-decoder.py $(call raw_decoder,$(1),$(2))
	$(PYTHON) $$< --part declarations $($(1)_decode_$(2)_trans_flags) $$(word 2,$$^) > $$@.tmp
	mv $$@.tmp $$@
endif
endef

define decoder_dependencies
$(filter %/$($(1)_target_dir)/$(interpreter:.c=.o),$(call guest_compile_objects,$(1))): $(call decoder_outputs,$(1),.c.inc)
$(filter $(addprefix %/$($(1)_target_dir)/,$($(1)_decoder_header_sources:.c=.o)),\
         $(call guest_compile_objects,$(1))): $(call decoder_outputs,$(1),.h)
endef

$(foreach cpu,$(architectures),\
    $(foreach dec,$($(cpu)_decoders),\
        $(eval $(call build_decoder,$(cpu),$(dec)))\
        $(eval $(call track_build_settings,$($(cpu)_generated)/decode-$(dec).flags,$(cpu)_decode_$(dec)_settings)))\
    $(if $($(cpu)_decoders),$(eval $(call decoder_dependencies,$(cpu)))))

define build_board
$(1)_board_settings := DTC=$(DTC) XXD=$(XXD) DTS=$($(1)_board_dts)
$(filter %/$($(1)_board_source:.c=.o),$(call guest_compile_objects,$(1))): $($(1)_generated)/board-dtb.inc
$($(1)_generated)/board.dtb: $($(1)_board_dts) $($(1)_generated)/board.flags
	@mkdir -p $$(@D)
	$(DTC) -I dts -O dtb -d $$(@D)/board.d -o $$@ $$<

$($(1)_generated)/board-dtb.inc: $($(1)_generated)/board.dtb
	{ printf '%s\n' '_Alignas(8) static const unsigned char board_dtb[] = {' && \
	  $(XXD) -i < $$< && printf '%s\n' '};'; } > $$@.tmp
	mv $$@.tmp $$@
endef

fdt_cpus := $(foreach cpu,$(architectures),$(if $($(cpu)_board_dts),$(cpu)))
$(foreach cpu,$(fdt_cpus),\
    $(eval $(call build_board,$(cpu)))\
    $(eval $(call track_build_settings,$($(cpu)_generated)/board.flags,$(cpu)_board_settings)))

define guest_goals
.PHONY: build-$(1) emulators-$(1) library-$(1) clean-$(1)
build-$(1) emulators-$(1): $($(1)_user_bin) $($(1)_system_bin)
library-$(1): $($(1)_user_core_bin) $($(1)_system_core_bin)

.PHONY: aemu-$(1) aemu-system-$(1) libaemu-user-$(1).so libaemu-system-$(1).so
aemu-$(1): $($(1)_user_bin)
aemu-system-$(1): $($(1)_system_bin)
libaemu-user-$(1).so: $($(1)_user_core_bin)
libaemu-system-$(1).so: $($(1)_system_core_bin)

clean-$(1):
	$(RM) -r $($(1)_objdir)
	$(RM) $($(1)_user_bin) $($(1)_system_bin) $($(1)_diff_bin) \
	    $($(1)_user_core_bin) $($(1)_system_core_bin)
endef

$(foreach cpu,$(architectures),$(eval $(call guest_goals,$(cpu))))

.PHONY: aemu_ref.so clean-common
aemu_ref.so: $(loongarch64_diff_bin)

clean-common:
	$(RM) -r $(common_objdir)

-include $(foreach cpu,$(fdt_cpus),$($(cpu)_generated)/board.d)
-include $(foreach group,$(compile_groups),$($(group)_compile_objs:.o=.d))
