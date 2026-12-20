# Single-chip Wormhole B0. The interpreter is built from source, without
# libttsim.so or the multi-chip Ethernet firmware.
wh_dir := hw/accel/wormhole
wh_src := $(wh_dir)/ttsim/src
wh_data := $(wh_dir)/ttsim/data/wh
wh_obj := $(common_objdir)/$(wh_dir)
wh_gen := $(wh_obj)/generated
wh_objects := $(wh_obj)/chip.o $(addprefix $(common_objdir)/$(wh_src)/,sim.o clock.o pcie.o rv32.o tile.o tensix.o)
wh_headers := $(addprefix $(wh_gen)/,riscv_decode.h tensix_decode.h tensix_regs.h tile_regs.h)

$(wh_gen)/riscv_decode.h: $(wh_src)/riscv_gen_decode.py
	@mkdir -p $(@D)
	$(PYTHON) $< $@.tmp
	mv $@.tmp $@

$(wh_gen)/tensix_decode.h: $(wh_src)/tensix_gen_decode.py $(wh_data)/tensix_isa.json
$(wh_gen)/tensix_regs.h: $(wh_src)/tensix_gen_regs.py $(wh_data)/tensix_regs.json
$(wh_gen)/tensix_decode.h $(wh_gen)/tensix_regs.h:
	@mkdir -p $(@D)
	$(PYTHON) $< --chip wh --out $@.tmp
	mv $@.tmp $@

$(wh_gen)/tile_regs.h: $(wh_src)/tile_gen_regs.py $(wh_data)/tile_regs.json
	@mkdir -p $(@D)
	$(PYTHON) $< --tile $(word 2,$^) --out $@.tmp
	mv $@.tmp $@

wh_flags := $(common_cppflags) $(host_cflags) -ffp-contract=off -fvisibility=hidden \
            $(common_pic_settings) -I$(wh_src) -I$(wh_gen)
wh_settings := CC=$(CC) FLAGS=[$(wh_flags)]
$(eval $(call track_build_settings,$(wh_obj)/compile.flags,wh_settings))
$(wh_objects): $(wh_obj)/%.o: $(wh_dir)/%.c $(wh_obj)/compile.flags | $(wh_headers)
	@mkdir -p $(@D)
	$(CC) $(wh_flags) -MD -MP -MF $(@:.o=.c.d) -c -o $@ $<
-include $(wh_objects:.o=.c.d)
