#include "trace.h"

int aemu_plugin_install_v4(const AemuPluginInfo* info, const char* args, AemuPluginCallbacks* ops) {
    ops->memory = Trace::memory;
    return Trace::open(info, args, ops);
}
