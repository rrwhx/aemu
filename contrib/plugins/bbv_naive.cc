#include "common.h"

namespace {

struct BbvNaiveState {
    const AemuPluginInfo* info;
    FILE* out;
    bool begin_after_ibar0x40;
    bool begin_collect;
    uint64_t interval_size = 1000000;
    uint64_t unique_trans_id = 1;
    uint64_t last_id = 0;
    uint64_t last_pc = UINT64_MAX;
    uint32_t last_insn = 0;
    uint64_t cur_block_count = 0;
    uint64_t cur_interval_count = 0;
    std::unordered_map<uint64_t, uint64_t> pc2id;
    std::unordered_map<uint64_t, uint64_t> interval_id_cnt;
};

void bbv_naive_end(void* opaque, const AemuPluginInsn* insn) {
    BbvNaiveState* state = static_cast<BbvNaiveState*>(opaque);
    uint32_t word;
    if (!loongarch_insn_word(insn, &word)) {
        return;
    }
    if (state->begin_after_ibar0x40 && !state->begin_collect) {
        if (word != LOONGARCH_IBAR_0X40) {
            return;
        }
        state->begin_collect = true;
    }

    if (state->last_pc == UINT64_MAX ||
        insn->pc != state->last_pc + 4 || is_loongarch_branch(state->last_insn)) {
        if (state->last_pc != UINT64_MAX) {
            state->interval_id_cnt[state->last_id] += state->cur_block_count;
            state->cur_block_count = 0;
        }
        auto found = state->pc2id.find(insn->pc);
        if (found == state->pc2id.end()) {
            state->pc2id[insn->pc] = state->unique_trans_id;
            state->last_id = state->unique_trans_id;
            ++state->unique_trans_id;
        } else {
            state->last_id = found->second;
        }
    }

    state->last_pc = insn->pc;
    state->last_insn = word;
    ++state->cur_block_count;
    ++state->cur_interval_count;

    if (state->cur_interval_count == state->interval_size) {
        fprintf(state->out, "T");
        for (const auto& entry : state->interval_id_cnt) {
            if (entry.first != 0) {
                fprintf(state->out, ":%" PRIu64 ":%" PRIu64 " ", entry.first, entry.second);
            }
        }
        fprintf(state->out, "\n");
        fflush(state->out);

        state->interval_id_cnt.clear();
        state->cur_interval_count = 0;
        state->cur_block_count = 0;
    }
}

void bbv_naive_stop(void* opaque) {
    BbvNaiveState* state = static_cast<BbvNaiveState*>(opaque);
    fflush(state->out);
    fclose(state->out);
    delete state;
}

} // namespace

int aemu_plugin_install_v4(const AemuPluginInfo* info, const char* args, AemuPluginCallbacks* ops) {
    if (!loongarch_plugin_info(info)) {
        return -1;
    }
    BbvNaiveState* state = new BbvNaiveState();
    state->info = info;
    state->begin_after_ibar0x40 = false;
    state->begin_collect = false;
    std::string bbv_file_name("bbv.txt");
    if (args[0]) {
        for (const std::string& option : split(args, ",")) {
            std::string key, value;
            if (!split_option(option, &key, &value)) {
                fprintf(stderr, "unknown option:%s\n", option.c_str());
                continue;
            }
            if (key == "interval") {
                uint64_t number;
                if (parse_u64(value, &number)) {
                    state->interval_size = number;
                }
            } else if (key == "bbv") {
                bbv_file_name = value;
            } else if (key == "ibar0x40") {
                uint64_t number;
                if (parse_u64(value, &number)) {
                    state->begin_after_ibar0x40 = number != 0;
                }
            } else {
                fprintf(stderr, "unknown option:%s\n", option.c_str());
            }
        }
    }
    state->out = open_file(bbv_file_name, "w");
    if (!state->out) {
        delete state;
        return -1;
    }
    ops->opaque = state;
    ops->end = bbv_naive_end;
    ops->stop = bbv_naive_stop;
    return 0;
}
