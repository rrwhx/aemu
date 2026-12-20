# Include after the main Makefile to reuse the selected Wormhole build.
.PHONY: tt-metal-bridge
tt-metal-bridge: $(build_prefix)libaemu-wh.so

$(build_prefix)libaemu-wh.so: tests/functional/tt-metal/bridge.c $(wh_objects) \
                            tests/functional/tt-metal/bridge.mk hw/accel/wormhole/chip.h
	$(CC) $(common_cppflags) $(host_cflags) $(common_pic_settings) -fvisibility=hidden \
	    -shared -Wl,--no-undefined -o $@ $(filter %.c %.o,$^) $(LDFLAGS) -lm
