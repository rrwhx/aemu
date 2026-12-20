#include "trace.h"

int aemu_plugin_install_v4(const AemuPluginInfo* info, const char* args, AemuPluginCallbacks* ops) {
    ops->begin = Trace::registers;
    ops->end = Trace::end;
    return Trace::open(info, args, ops);
}
