plugin_srcdir := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
plugin_root := $(abspath $(plugin_srcdir)/../..)
plugin_outdir := $(abs_build_dir)/plugins
plugin_objdir := $(abs_build_dir)/obj/plugins
plugin_build_files := $(plugin_srcdir)/Makefile $(plugin_srcdir)/Makefile.inc \
                      $(plugin_root)/configs/build.mak

CXX ?= g++
CXXFLAGS ?= -g $(optimization)
plugin_cppflags := -I$(plugin_root)/include -I$(plugin_srcdir)
plugin_cxxflags := -std=c++11 $(warning_flags) $(CXXFLAGS) -fPIC

# Local sources in plugins/ can override examples with the same name.
plugin_local_sources := $(notdir $(wildcard $(plugin_root)/plugins/*.cc))
plugin_examples := $(filter-out $(plugin_local_sources),$(notdir $(wildcard $(plugin_srcdir)/*.cc)))
plugin_sources := $(plugin_local_sources) $(plugin_examples)
plugin_local_objects := $(addprefix $(plugin_objdir)/,$(plugin_local_sources:.cc=.o))
plugin_example_objects := $(addprefix $(plugin_objdir)/,$(plugin_examples:.cc=.o))
plugin_objects := $(plugin_local_objects) $(plugin_example_objects)
plugin_libraries := $(addprefix $(plugin_outdir)/lib,$(plugin_sources:.cc=.so))

.PHONY: plugins clean-plugins
plugins: $(plugin_libraries)
# The output directory may contain third-party plugins. Keep a receipt for
# each successful link, even if its source is later removed or renamed.
plugin_built := $(notdir $(wildcard $(plugin_objdir)/lib*.so.built))
clean-plugins:
	$(RM) $(addprefix $(plugin_outdir)/,$(plugin_built:.built=))
	$(RM) -r $(plugin_objdir)

define compile_plugin
@mkdir -p $(@D)
$(CXX) $(CPPFLAGS) $(plugin_cppflags) $(plugin_cxxflags) -MD -MP -c -o $@ $<
endef

ifneq ($(plugin_local_objects),)
$(plugin_local_objects): $(plugin_objdir)/%.o: $(plugin_root)/plugins/%.cc
	$(compile_plugin)
endif
$(plugin_example_objects): $(plugin_objdir)/%.o: $(plugin_srcdir)/%.cc
	$(compile_plugin)
$(plugin_objects): $(plugin_build_files) $(plugin_objdir)/compile.flags

$(plugin_libraries): $(plugin_outdir)/lib%.so: $(plugin_objdir)/%.o $(plugin_objdir)/link.flags
	@mkdir -p $(@D)
	$(CXX) -shared -o $@ $< $(LDFLAGS) $(LDLIBS)
	@touch $(plugin_objdir)/$(@F).built

plugin_compile_settings := CXX=$(CXX) CPPFLAGS=$(CPPFLAGS) $(plugin_cppflags) \
                           CXXFLAGS=$(plugin_cxxflags) LOCAL=$(plugin_local_sources)
plugin_link_settings := CXX=$(CXX) LDFLAGS=[$(LDFLAGS)] LDLIBS=[$(LDLIBS)]
$(eval $(call track_build_settings,$(plugin_objdir)/compile.flags,plugin_compile_settings))
$(eval $(call track_build_settings,$(plugin_objdir)/link.flags,plugin_link_settings))

-include $(plugin_objects:.o=.d)
