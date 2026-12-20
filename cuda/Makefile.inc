# Host-only SM100 driver and opt-in CUDA runtimes. Keep vendor library
# names in a private directory, away from the normal emulator binaries.
cuda_dir := $(build_prefix)cuda
cuda_driver := $(build_prefix)libaemu-cuda.so
cuda_abis := 12 13
cuda_runtimes := $(addprefix $(cuda_dir)/libcudart.so.,$(cuda_abis))
cuda_tool := $(build_prefix)aemu-cuda
cuda_obj := $(common_objdir)/cuda
cuda_driver_objects := $(addprefix $(cuda_obj)/,driver.o entry.o dispatch.o graph.o image.o memory.o vmm.o module.o replay.o tensor-map.o)
cuda_objects := $(cuda_driver_objects) $(cuda_obj)/main.o

$(cuda_objects): $(cuda_obj)/%.o: cuda/%.c $(common_objdir)/compile.flags $(common_objdir)/pic.flags | $(feature_headers)
	@mkdir -p $(@D)
	$(CC) $(common_pic_guard) $(common_host_flags) $(cuda_extra_flags) $(pic_cflags) -MD -MP -c -o $@ $<

cuda_runtime_objects := $(foreach abi,$(cuda_abis),$(cuda_obj)/runtime$(abi).o)
$(cuda_runtime_objects): $(cuda_obj)/runtime%.o: cuda/runtime.c $(common_objdir)/compile.flags $(common_objdir)/pic.flags | $(feature_headers)
	@mkdir -p $(@D)
	$(CC) $(common_pic_guard) $(common_host_flags) $(pic_cflags) -DCUDART_MAJOR=$* -MD -MP -c -o $@ $<

-include $(cuda_objects:.o=.d) $(cuda_runtime_objects:.o=.d)

$(cuda_obj)/image.o: private cuda_extra_flags := $(zstd_flags)
$(cuda_obj)/image.o: $(common_objdir)/zstd.flags

# Clang resolves sanitizer hooks when linking the instrumented executable.
cuda_shared_flags := -shared
ifeq ($(findstring -fsanitize,$(LDFLAGS)),)
cuda_shared_flags += -Wl,--no-undefined
endif
cuda_link_settings := ZSTD=[$(zstd_libs)] CC=$(CC) LDFLAGS=[$(LDFLAGS)] ENGINE=[$(sm100_objects)]
$(eval $(call track_build_settings,$(cuda_obj)/link.flags,cuda_link_settings))
$(cuda_driver): $(cuda_driver_objects) $(sm100_objects) cuda/driver.map $(cuda_obj)/link.flags
	$(CC) $(LDFLAGS) $(cuda_shared_flags) -Wl,--version-script=cuda/driver.map \
	    -Wl,-soname,libaemu-cuda.so -o $@ $(filter %.o,$^) $(zstd_libs) -lm

$(cuda_obj)/runtime%.map: cuda/runtime.map
	@mkdir -p $(@D)
	sed 's/@MAJOR@/$*/g' $< > $@

$(cuda_runtimes): $(cuda_dir)/libcudart.so.%: $(cuda_obj)/runtime%.o $(cuda_driver) $(cuda_obj)/runtime%.map
	@mkdir -p $(@D)
	$(CC) $(LDFLAGS) $(cuda_shared_flags) -Wl,--version-script=$(cuda_obj)/runtime$*.map \
	    -Wl,-soname,$(@F) -Wl,-rpath,'$$ORIGIN/..' -o $@ $< $(cuda_driver)

$(cuda_tool): $(cuda_obj)/main.o $(cuda_driver)
	$(CC) $(LDFLAGS) -Wl,-rpath,'$$ORIGIN' -o $@ $^

$(cuda_dir)/libcuda.so.1: $(cuda_driver)
	@mkdir -p $(@D)
	ln -sf ../libaemu-cuda.so $@
$(cuda_dir)/libcuda.so: $(cuda_dir)/libcuda.so.1
	ln -sf libcuda.so.1 $@
$(cuda_dir)/libcudart.so: $(cuda_dir)/libcudart.so.12
	ln -sf libcudart.so.12 $@

.PHONY: cuda clean-cuda
cuda: $(cuda_tool) $(cuda_dir)/libcuda.so $(cuda_dir)/libcudart.so $(cuda_runtimes)
clean-common: clean-cuda
clean-cuda:
	$(RM) $(cuda_driver) $(cuda_tool) $(cuda_runtimes) $(cuda_dir)/libcuda.so $(cuda_dir)/libcuda.so.1 $(cuda_dir)/libcudart.so

cuda_api_test := $(common_objdir)/tests/cuda-api
cuda_runtime_tests := $(addprefix $(common_objdir)/tests/cuda-runtime,$(cuda_abis))
$(cuda_api_test): tests/functional/cuda/api.c include/aemu/cuda.h $(cuda_driver)
	@mkdir -p $(@D)
	$(CC) $(common_host_flags) $(LDFLAGS) -o $@ $< $(cuda_driver) -Wl,-rpath,'$$ORIGIN/../../..'
$(cuda_runtime_tests): $(common_objdir)/tests/cuda-runtime%: tests/functional/cuda/runtime.c $(cuda_dir)/libcudart.so.% $(cuda_driver) include/aemu/cuda.h
	@mkdir -p $(@D)
	$(CC) $(common_host_flags) $(LDFLAGS) -DCUDART_MAJOR=$* -o $@ $< $(cuda_dir)/libcudart.so.$* $(cuda_driver) -Wl,-rpath,'$$ORIGIN/../../../cuda:$$ORIGIN/../../..'

.PHONY: check-cuda
check-cuda: cuda $(cuda_api_test) $(cuda_runtime_tests)
	$(PYTHON) tests/functional/cuda/check.py --build-dir "$(abs_build_dir)"


.PHONY: check-cuda-sdk
check-cuda-sdk: cuda
	$(PYTHON) tests/functional/cuda/compat.py --build-dir "$(abs_build_dir)" $(CUDA_SDKS)
