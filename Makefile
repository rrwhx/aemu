.DEFAULT_GOAL := all
# All compilation and link rules are explicit.
MAKEFLAGS += -r
BUILD_DIR ?= build
abs_build_dir := $(abspath $(BUILD_DIR))
ifeq ($(filter-out / $(CURDIR),$(abs_build_dir)),)
$(error Use a separate build directory)
endif
architectures := $(basename $(notdir $(wildcard configs/targets/*.mak)))
maintenance := $(if $(MAKECMDGOALS),$(if $(filter-out clean clean-% distclean help,$(MAKECMDGOALS)),,1))

# configure also uses this graph to check a candidate configuration.
ifeq ($(maintenance),)
CONFIG_HOST := $(abs_build_dir)/config-host.mak
ifeq ($(wildcard $(CONFIG_HOST)),)
$(error Run ./configure first, or run $(CURDIR)/configure from your build directory)
endif
include $(CONFIG_HOST)
ifeq ($(PROBE_OUTPUT),)
$(CONFIG_HOST): configure configs/probes.mak configs/configure.mak configs/build.mak
	@echo 'Build settings changed, running config.status'
	@"$(dir $(CONFIG_HOST))config.status"
else
include configs/probes.mak
endif
endif

ifneq ($(filter command line,$(origin TARGET_CPU) $(origin DIFF)),)
$(error Use make aemu-ARCH, aemu-system-ARCH or aemu_ref.so)
endif
ifeq ($(GDB),1)
$(error GDB=1 has been removed)
endif
ifeq ($(CLI),1)
$(error Use -monitor stdio at runtime in place of CLI=1)
endif
ifeq ($(COSIM),1)
$(error Build aemu_ref.so and select DIFF_MODE_COSIM at initialization)
endif

.PHONY: all emulators libraries clean
all: emulators libraries
emulators: $(addprefix emulators-,$(architectures))
libraries: $(addprefix library-,$(architectures))
clean: clean-common clean-plugins $(addprefix clean-,$(architectures))

build_path = $(patsubst $(CURDIR)/%,%,$(abspath $(1)))
build_prefix := $(call build_path,$(abs_build_dir))/
common_objdir := $(build_prefix)obj/common

include configs/build.mak
include hw/Makefile.inc
include accel/interp/Makefile.inc
include contrib/plugins/Makefile.inc
include cuda/Makefile.inc
include tests/Makefile.inc
include configs/configure.mak

# Normalize absolute and relative artifact goals to the same build node.
plugin_file_patterns := $(addprefix $(abs_build_dir)/,plugins/% obj/plugins/%)
artifact_path = $(if $(filter $(plugin_file_patterns),$(abspath $(1))),$(abspath $(1)),$(call build_path,$(1)))
artifact_goals := $(foreach goal,$(MAKECMDGOALS),$(if $(filter $(addprefix $(abs_build_dir)/,\
    aemu-% libaemu-user-%.so libaemu-system-%.so libaemu-cuda.so aemu_ref.so obj/% plugins/% cuda/%),$(abspath $(goal))),$(goal)))
$(foreach goal,$(artifact_goals),$(if $(filter-out $(call artifact_path,$(goal)),$(goal)),\
    $(eval $(goal): $(call artifact_path,$(goal)))))
