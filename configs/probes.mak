# Only configure includes this file. Keep probes out of normal builds.
host_machine := $(shell $(CC) -dumpmachine)
# Test both the compiler and the linker. Accepting -flto is insufficient
# when the corresponding linker plugin is missing.
lto_probe := $(shell printf '%s\n' 'int main(void) { return 0; }' | \
    $(CC) -Werror $(CFLAGS) -flto=auto -x c - $(LDFLAGS) -o /dev/null >/dev/null 2>&1 && echo 1 || echo 0)
native_probe := $(shell for flags in '-march=native -mtune=native' '-mcpu=native' '-march=native' '-mtune=native'; do \
    if $(CC) -Werror $$flags -x c -c /dev/null -o /dev/null >/dev/null 2>&1; then \
        echo $$flags; break; fi; done)

# The final header and link checks run in the doctor target with the same
# flags as the corresponding objects. Save both positive and negative probes.
define probe_package
ifneq ($($(1)),0)
$(1)_LIBS := $$(shell $$(PKG_CONFIG) --libs '$(2)' 2>/dev/null)
ifneq ($$(strip $$($(1)_LIBS)),)
$(1)_CFLAGS := $$(shell $$(PKG_CONFIG) --cflags '$(2)' 2>/dev/null)
endif
endif
endef
$(eval $(call probe_package,SLIRP,slirp >= 4.1))
$(eval $(call probe_package,ZSTD,libzstd))

probe_keys := host_machine lto_probe native_probe SLIRP_LIBS SLIRP_CFLAGS ZSTD_LIBS ZSTD_CFLAGS
