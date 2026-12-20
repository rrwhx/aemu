# Configure supplies the toolchain and probe results. Command-line settings
# can narrow a feature or adjust the flags for a single make invocation.
check_value = $(if $(and $(filter 1,$(words $($(1)))),$(filter $(2),$($(1)))),,\
                  $(error Invalid $(1)=$($(1)). Expected one of $(2)))
OPT_LEVEL ?= $(if $(filter 1,$(DEBUG)),g,3)
# configure writes the defaults. Clean and help also work without a profile.
ifeq ($(maintenance),)
$(foreach name,DEBUG STAT PLUGIN NATIVE,$(call check_value,$(name),0 1))
$(foreach name,LTO SLIRP ZSTD,$(call check_value,$(name),auto 0 1))
$(call check_value,OPT_LEVEL,0 1 2 3 g s)

lto_enabled := $(if $(filter auto,$(LTO)),$(if $(filter 1,$(DEBUG)),0,$(lto_probe)),$(LTO))
optimization := -O$(OPT_LEVEL)$(if $(filter 1,$(lto_enabled)), -flto=auto)
warning_flags := -Wall -Werror
# Keep guest floating-point operations separate unless fusion is explicit.
ifeq ($(NATIVE),1)
ifeq ($(native_probe),)
$(error $(CC) does not support native host tuning)
endif
native_flags := $(native_probe) -ffp-contract=off
endif
LDFLAGS ?= $(strip $(optimization) $(native_flags))

# A requested package must have been found at configure time. Automatic
# detection leaves the optional code disabled when the package is missing.
define optional_package
ifneq ($($(1)),0)
ifneq ($$(strip $$($(1)_LIBS)),)
$(2)_libs := $$($(1)_LIBS)
$(2)_flags := -D$(3) $$($(1)_CFLAGS)
else ifeq ($($(1)),1)
$$(error $(1)=1 requires $(4). Check pkg-config and re-run configure)
endif
endif
endef
$(eval $(call optional_package,SLIRP,slirp,HAVE_LIBSLIRP,libslirp >= 4.1))
$(eval $(call optional_package,ZSTD,zstd,HAVE_LIBZSTD,libzstd))
endif
.DELETE_ON_ERROR:

# Compare the stamp at parse time to support unchanged builds and make -q.
# Arguments are the stamp path and the variable holding the current settings.
.PHONY: force-settings
define track_build_settings
ifneq ("$$(file <$(1))","$$($(2))")
$(1): force-settings
endif
$(1):
	@mkdir -p $$(@D)
	@printf '%s\n' '$$(subst ','"'"',$$($(2)))' > $$@.tmp.$$$$$$$$ && mv $$@.tmp.$$$$$$$$ $$@
endef
