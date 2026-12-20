#include "trace.h"

int aemu_plugin_install_v4(const AemuPluginInfo* info, const char* args, AemuPluginCallbacks* ops) {
    ops->begin = Trace::begin;
    ops->end = Trace::end;
    ops->gpr = Trace::gpr;
    ops->memory = Trace::memory;
    ops->atomic = Trace::atomic;
    ops->syscall = Trace::syscall;
    ops->syscall_ret = Trace::syscall_ret;
    return Trace::open(info, args, ops);
}
