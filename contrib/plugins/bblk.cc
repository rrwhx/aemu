#include "common.h"

namespace {

struct BblkState {
    const AemuPluginInfo* info;
    FILE* out;
    bool begin_after_ibar0x40;
    uint64_t last_pc = UINT64_MAX;
    uint32_t last_insn = 0;
    uint64_t unique_trans_id = 1;
    std::set<std::pair<uint64_t, uint64_t>> bblks;
    std::pair<uint64_t, uint64_t> cur_bblk = {0, 0};
};

void split_overlap_bblk(BblkState* state) {
    // O(nlogn) decompose overlapping basic blocks(endpc is the same but startpc is different)
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> endpc2bblk;
    for (const auto& iter : state->bblks) {
        state->cur_bblk = iter;
        if (endpc2bblk.count(state->cur_bblk.second)) {
            auto old_bblk = endpc2bblk[state->cur_bblk.second];
            if (old_bblk.first < state->cur_bblk.first) {
                // old_bblk include cur_bblk, need split old_bblk
                endpc2bblk.erase(old_bblk.second);
                std::pair<uint64_t, uint64_t> new_bblk(old_bblk.first, state->cur_bblk.first - 4);
                endpc2bblk[new_bblk.second] = new_bblk;
                endpc2bblk[state->cur_bblk.second] = state->cur_bblk;
            } else if (old_bblk.first > state->cur_bblk.first) {
                // cur_bblk include old_bblk, need split cur_bblk
                state->cur_bblk.second = old_bblk.first - 4;
                endpc2bblk[state->cur_bblk.second] = state->cur_bblk;
            }
        } else {
            endpc2bblk[state->cur_bblk.second] = state->cur_bblk;
        }
    }
    // O(nlogn) decompose overlapping basic blocks(startpc is the same but endpc is different)
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> startpc2bblk;
    for (const auto& iter : endpc2bblk) {
        state->cur_bblk = iter.second;
        if (startpc2bblk.count(state->cur_bblk.first)) {
            auto old_bblk = startpc2bblk[state->cur_bblk.first];
            if (old_bblk.second > state->cur_bblk.second) {
                // old_bblk include cur_bblk, need split old_bblk
                startpc2bblk.erase(old_bblk.first);
                std::pair<uint64_t, uint64_t> new_bblk(state->cur_bblk.second + 4, old_bblk.second);
                startpc2bblk[new_bblk.first] = new_bblk;
                startpc2bblk[state->cur_bblk.first] = state->cur_bblk;
            } else if (old_bblk.second < state->cur_bblk.second) {
                // cur_bblk include old_bblk, need split cur_bblk
                state->cur_bblk.first = old_bblk.second + 4;
                startpc2bblk[state->cur_bblk.first] = state->cur_bblk;
            }
        } else {
            startpc2bblk[state->cur_bblk.first] = state->cur_bblk;
        }
    }

    state->bblks.clear();
    for (const auto& iter : startpc2bblk) {
        state->bblks.insert(iter.second);
    }
}

void bblk_end(void* opaque, const AemuPluginInsn* insn) {
    BblkState* state = static_cast<BblkState*>(opaque);
    uint32_t word;
    if (!loongarch_insn_word(insn, &word)) {
        return;
    }
    if (state->begin_after_ibar0x40 && state->last_pc == UINT64_MAX) {
        if (word == LOONGARCH_IBAR_0X40) {
            state->last_pc = insn->pc;
            state->last_insn = word;
            state->cur_bblk.first = insn->pc;
        }
        return;
    }

    if (state->last_pc == UINT64_MAX) {
        state->cur_bblk.first = insn->pc;
    } else if (insn->pc != state->last_pc + 4 || is_loongarch_branch(state->last_insn)) {
        // O(nlogn) identify the begin and end of a basic block(may split later)
        // last inst is a taken control inst(include trap) or is a not taken cond br
        state->cur_bblk.second = state->last_pc;
        lsassert(state->cur_bblk.first <= state->cur_bblk.second);
        state->bblks.insert(state->cur_bblk);
        state->cur_bblk.first = insn->pc;
    }
    if (word == LOONGARCH_IBAR_0X41) {
        state->cur_bblk.second = insn->pc;
        lsassert(state->cur_bblk.first <= state->cur_bblk.second);
        state->bblks.insert(state->cur_bblk);
    }

    state->last_pc = insn->pc;
    state->last_insn = word;
}

void bblk_stop(void* opaque) {
    BblkState* state = static_cast<BblkState*>(opaque);
    split_overlap_bblk(state);

    for (const auto& iter : state->bblks) {
        fprintf(state->out, "id:%" PRIu64 ", pc:%" PRIx64 ", bb_insn_num:%" PRIu64 "\n",
                state->unique_trans_id++, iter.first, ((iter.second - iter.first) / 4) + 1);
    }

    fflush(state->out);
    fclose(state->out);
    delete state;
}

} // namespace

int aemu_plugin_install_v4(const AemuPluginInfo* info, const char* args, AemuPluginCallbacks* ops) {
    if (!loongarch_plugin_info(info)) {
        return -1;
    }
    BblkState* state = new BblkState();
    state->info = info;
    state->begin_after_ibar0x40 = false;
    std::string bblk_file_name("bblk.txt");
    if (args[0]) {
        for (const std::string& option : split(args, ",")) {
            std::string key, value;
            if (!split_option(option, &key, &value)) {
                fprintf(stderr, "unknown option:%s\n", option.c_str());
                continue;
            }
            if (key == "bblk") {
                bblk_file_name = value;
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
    state->out = open_file(bblk_file_name, "w");
    if (!state->out) {
        delete state;
        return -1;
    }
    ops->opaque = state;
    ops->end = bblk_end;
    ops->stop = bblk_stop;
    return 0;
}
