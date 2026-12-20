#include "common.h"

namespace {

struct HotFuncState {
    ElfSymbols symbols;
    FILE* out;
    std::unordered_map<uint64_t, uint64_t> pc_cnt;
};

void hot_func_begin(void* opaque, uint64_t pc) {
    HotFuncState* state = static_cast<HotFuncState*>(opaque);
    ++state->pc_cnt[pc];
}

void hot_func_stop(void* opaque) {
    HotFuncState* state = static_cast<HotFuncState*>(opaque);
    uint64_t total_cnt = 0;
    std::unordered_map<int64_t, uint64_t> func_cnt;
    for (const auto& kv : state->pc_cnt) {
        int64_t index = state->symbols.find(kv.first);
        total_cnt += kv.second;
        func_cnt[index < 0 ? -1 : index] += kv.second;
    }

    std::multimap<uint64_t, int64_t, std::greater<uint64_t>> sortedByValue;
    for (const auto& kv : func_cnt) {
        sortedByValue.insert(std::make_pair(kv.second, kv.first));
    }

    fprintf(state->out, "total_cnt:%" PRIu64 "\n", total_cnt);

    uint64_t acc_cnt = 0;
    for (const auto& vk : sortedByValue) {
        acc_cnt += vk.first;
        fprintf(state->out, "%-40s:%" PRIu64 ", %f%%, %f%%\n", state->symbols.name(vk.second),
                vk.first, double(vk.first) / total_cnt * 100, double(acc_cnt) / total_cnt * 100);
    }

    fclose(state->out);
    delete state;
}

} // namespace

int aemu_plugin_install_v4(const AemuPluginInfo* info, const char* args, AemuPluginCallbacks* ops) {
    if (!loongarch_plugin_info(info)) {
        return -1;
    }
    if (!args[0]) {
        fprintf(stderr, "elf file name needed\n");
        return -1;
    }
    HotFuncState* state = new HotFuncState();
    std::string elf_file_name;
    std::string log_file_name;
    for (const std::string& option : split(args, ",")) {
        std::string key, value;
        if (!split_option(option, &key, &value)) {
            fprintf(stderr, "unknown option:%s\n", option.c_str());
            continue;
        }
        if (key == "elf_file") {
            elf_file_name = value;
        } else if (key == "log_file") {
            log_file_name = value;
        } else {
            fprintf(stderr, "unknown option:%s\n", option.c_str());
        }
    }
    if (elf_file_name.empty() || log_file_name.empty()) {
        fprintf(stderr, "elf_file and log_file are required\n");
        delete state;
        return -1;
    }
    if (!state->symbols.load(elf_file_name.c_str())) {
        delete state;
        return -1;
    }
    state->out = open_file(log_file_name, "w");
    if (!state->out) {
        delete state;
        return -1;
    }
    ops->opaque = state;
    ops->begin = hot_func_begin;
    ops->stop = hot_func_stop;
    return 0;
}
