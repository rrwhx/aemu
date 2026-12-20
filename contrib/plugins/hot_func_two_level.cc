#include "common.h"

namespace {

struct HotFuncTwoLevelState {
    const AemuPluginInfo* info;
    ElfSymbols symbols;
    FILE* out;
    std::unordered_map<uint64_t, std::unordered_map<uint64_t, uint64_t>> pc_cnt;
};

void hot_func_two_level_begin(void* opaque, uint64_t pc) {
    HotFuncTwoLevelState* state = static_cast<HotFuncTwoLevelState*>(opaque);
    uint64_t caller;
    if (!state->info->read_reg(state->info->cpu, 1, &caller)) {
        return;
    }
    ++state->pc_cnt[caller][pc];
}

void hot_func_two_level_stop(void* opaque) {
    HotFuncTwoLevelState* state = static_cast<HotFuncTwoLevelState*>(opaque);
    std::unordered_map<int64_t, std::unordered_map<int64_t, uint64_t>> func_cnt;
    std::unordered_map<int64_t, uint64_t> func_cnt_total;
    for (const auto& kv : state->pc_cnt) {
        int64_t stem_func_index = state->symbols.find(kv.first);
        auto& counts = func_cnt[stem_func_index];
        auto& total = func_cnt_total[stem_func_index];
        for (const auto& leaf : kv.second) {
            int64_t leaf_func_index = state->symbols.find(leaf.first);
            counts[leaf_func_index] += leaf.second;
            total += leaf.second;
        }
    }

    std::multimap<uint64_t, int64_t, std::greater<uint64_t>> sortedByValue;
    for (const auto& kv : func_cnt_total) {
        sortedByValue.insert(std::make_pair(kv.second, kv.first));
    }

    for (const auto& vk : sortedByValue) {
        std::multimap<uint64_t, int64_t, std::greater<uint64_t>> sortedByValue2;
        for (const auto& kv : func_cnt[vk.second]) {
            sortedByValue2.insert(std::make_pair(kv.second, kv.first));
        }
        for (const auto& leaf : sortedByValue2) {
            fprintf(state->out, "%s;%s %" PRIu64 "\n", state->symbols.name(vk.second),
                    state->symbols.name(leaf.second), leaf.first);
        }
    }

    fclose(state->out);
    delete state;
}

} // namespace

int aemu_plugin_install_v4(const AemuPluginInfo* info, const char* args, AemuPluginCallbacks* ops) {
    if (!loongarch_plugin_info(info) || info->gpr_count < 2) {
        return -1;
    }
    if (!args[0]) {
        fprintf(stderr, "elf file name needed\n");
        return -1;
    }
    HotFuncTwoLevelState* state = new HotFuncTwoLevelState();
    state->info = info;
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
    ops->begin = hot_func_two_level_begin;
    ops->stop = hot_func_two_level_stop;
    return 0;
}
