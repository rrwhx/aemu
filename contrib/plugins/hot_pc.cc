#include "plugins/aemu-plugin.h"
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <unordered_map>

namespace {
struct HotPC {
    FILE* out;
    std::unordered_map<uint64_t, uint64_t> counts;
};

void count(void* opaque, uint64_t pc) {
    ++static_cast<HotPC*>(opaque)->counts[pc];
}

void report(void* opaque) {
    HotPC* stats = static_cast<HotPC*>(opaque);
    uint64_t total = 0, cumulative = 0;
    std::multimap<uint64_t, uint64_t, std::greater<uint64_t>> sorted;
    for (const auto& entry : stats->counts) {
        sorted.emplace(entry.second, entry.first);
        total += entry.second;
    }
    for (const auto& entry : sorted) {
        cumulative += entry.first;
        fprintf(stats->out, "%016" PRIx64 ":%" PRIu64 ", %f%%, %f%%\n", entry.second,
                entry.first, 100.0 * entry.first / total, 100.0 * cumulative / total);
    }
    fclose(stats->out);
    delete stats;
}
} // namespace

int aemu_plugin_install_v4(const AemuPluginInfo* info, const char* args, AemuPluginCallbacks* ops) {
    if (info->abi != AEMU_PLUGIN_ABI || strncmp(args, "log_file=", 9)) {
        return -1;
    }
    FILE* out = fopen(args + 9, "w");
    if (!out) {
        perror(args + 9);
        return -1;
    }
    ops->opaque = new HotPC{out, {}};
    ops->begin = count;
    ops->stop = report;
    return 0;
}
