# Host tests link the same objects as the emulator. Keep the fixtures small
# enough to run without a target CPU, a board or a guest toolchain.
host_tests := engines dma bus lifecycle gb100 virtio-services virtio queues
test_dir := $(common_objdir)/tests
test_bin := $(test_dir)/bin
pci_tests := $(addprefix $(test_bin)/,$(filter-out engines,$(host_tests)))
pci_host := $(core_hw_sources) hw/core/clock.c hw/core/device-timer.c \
            hw/core/device.c $(pci_sources)
engines_test_sources := tests/functional/accelerator/engines.c tests/functional/b200/engine.c \
                        hw/accel/mi300x.c $(ethos_sources)
engines_test_extra := $(sm100_objects) $(wh_objects)
dma_test_sources := tests/functional/pci/dma.c
bus_test_sources := tests/functional/pci/bus.c $(pci_host)
lifecycle_test_sources := tests/functional/pci/lifecycle.c $(pci_host) hw/accel/accelerator.c hw/accel/attach.c
gb100_test_sources := tests/functional/pci/gb100.c $(pci_host) $(gb100_sources)
gb100_test_extra := $(sm100_objects)
gb100_test_libs := -lz
virtio-services_test_sources := tests/functional/pci/virtio-services.c $(bus_sources) \
                                hw/virtio/virtio.c hw/virtio/virtio-stream.c
virtio_test_sources := tests/functional/pci/virtio.c $(pci_host) hw/virtio/virtio.c \
                       hw/virtio/virtio-pci.c $(net_sources)
virtio_test_libs := $(slirp_libs)
queues_test_sources := tests/functional/nvme/queues.c $(pci_host) $(nvme_sources) $(block_sources)
queues_test_libs := -lz $(zstd_libs)

define host_test
$(1)_test_objects := $(sort $(addprefix $(common_objdir)/,$($(1)_test_sources:.c=.o) hw/core/dma.o) \
                             $($(1)_test_extra))
$(1)_test_settings := CC=$(CC) LDFLAGS=[$(LDFLAGS)] LIBS=[$($(1)_test_libs)] \
                      OBJECTS=[$$($(1)_test_objects)]
$(test_bin)/$(1): $$($(1)_test_objects) $(test_bin)/$(1).flags
	$(CC) $(LDFLAGS) -o $$@ $$(filter %.o,$$^) $($(1)_test_libs) -lm
endef

$(foreach name,$(host_tests),$(eval $(call host_test,$(name)))\
    $(eval $(call track_build_settings,$(test_bin)/$(name).flags,$(name)_test_settings)))

test_objects := $(filter $(test_dir)/%,$(foreach name,$(host_tests),$($(name)_test_objects)))
$(test_objects): $(common_objdir)/%.o: %.c $(common_objdir)/compile.flags $(common_objdir)/pic.flags | $(feature_headers)
	@mkdir -p $(@D)
	$(CC) $(common_pic_guard) $(common_host_flags) -MD -MP -c -o $@ $<
-include $(test_objects:.o=.d)

.PHONY: check check-frontend check-block check-pci check-devices check-engines check-accelerators check-sanitize
check: check-frontend check-devices check-accelerators check-cuda

# Checkout-only checks stay separate from builds in release archives.
CLANG_FORMAT ?= clang-format
.PHONY: check-maintenance
# The bracket expression keeps the workspace check from matching itself.
check-maintenance:
	@if git grep -nE '\.ai[-]workspace' -- . ':!AGENTS.md' ':!.gitignore'; then \
	    echo 'Use a configurable path instead of a private workspace path.' >&2; \
	    exit 1; \
	else \
	    test $$? -eq 1; \
	fi
	$(PYTHON) scripts/check-qemu-sources.py
	$(PYTHON) scripts/check-docs.py
	$(PYTHON) scripts/format.py --check --clang-format "$(CLANG_FORMAT)"

# The frontend suite runs its own make probes with independent build profiles.
check-frontend: all $(loongarch64_diff_bin)
	$(PYTHON) scripts/check-qemu-sources.py
	env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL -u MAKEOVERRIDES -u BUILD_DIR -u CONFIG_HOST \
	    -u CFLAGS -u CPPFLAGS -u LDFLAGS -u LDLIBS CC="$(CC)" HOST_CC="$(CC)" \
	    $(PYTHON) tests/functional/frontend/check.py --build-dir "$(abs_build_dir)" --require-reference \
	    $(if $(filter 1,$(STAT)),--stat) $(if $(filter 1,$(PLUGIN)),--plugins)

HOST_CC ?= $(CC)
check-block:
	HOST_CC="$(HOST_CC)" ZSTD_FLAGS="$(zstd_flags)" ZSTD_LIBS="$(zstd_libs)" \
	    $(PYTHON) tests/functional/block/check.py

check-devices: check-block check-pci

check-pci: $(pci_tests)
	$(PYTHON) tests/functional/pci/check.py $^

check-engines: $(test_bin)/engines
	$(test_bin)/engines
	HOST_CC="$(HOST_CC)" $(PYTHON) tests/functional/b200/check-tools.py

check-accelerators: check-engines $(foreach cpu,$(architectures),$($(cpu)_system_bin))
	$(PYTHON) tests/functional/accelerator/check.py --build-dir "$(abs_build_dir)" \
	    $(if $(B200_CUBIN),--b200-cubin "$(B200_CUBIN)")

sanitize_flags := -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all
# Keep the configured compiler and dependencies, but isolate instrumented objects.
check-sanitize:
	$(MAKE) CONFIG_HOST="$(CONFIG_HOST)" BUILD_DIR="$(abs_build_dir)/sanitize" \
	    HOST_CC="$(CC) $(sanitize_flags)" LTO=0 CFLAGS="-g -O1 $(sanitize_flags)" \
	    LDFLAGS="$(sanitize_flags)" check-devices check-engines check-cuda

ifneq ($(wildcard $(abs_build_dir)/sanitize/obj/common),)
.PHONY: clean-sanitize
clean: clean-sanitize
clean-sanitize:
	$(MAKE) BUILD_DIR="$(abs_build_dir)/sanitize" clean-common
endif
