#include "common.h"

namespace {

struct BbvInfo {
    uint64_t id;
    uint64_t start_pc;
    uint64_t icount;
    uint64_t enter_num;
};

struct BbvState {
    const AemuPluginInfo* info;
    FILE* out;
    bool begin_after_ibar0x40;
    bool begin_collect;
    uint64_t interval_size = 1000000;
    uint64_t cur_interval_count = 0;
    uint64_t interval_num = 0;
    std::map<uint64_t, BbvInfo> startpc2bbv;
    std::set<uint64_t> cur_interval_start_pc;
};

void bbv_end(void* opaque, const AemuPluginInsn* insn) {
    BbvState* state = static_cast<BbvState*>(opaque);
    uint32_t word;
    if (!loongarch_insn_word(insn, &word)) {
        return;
    }
    // begin collect bbv after exec ibar 0x40
    if (state->begin_after_ibar0x40 && !state->begin_collect) {
        if (word == LOONGARCH_IBAR_0X40) {
            state->begin_collect = true;
        } else {
            return;
        }
    }

    auto block = state->startpc2bbv.find(insn->pc);
    if (block != state->startpc2bbv.end()) {
        block->second.enter_num++;
        state->cur_interval_start_pc.insert(insn->pc);
    }

    state->cur_interval_count++;

    if (state->cur_interval_count == state->interval_size) {
        state->interval_num++;
        fprintf(state->out, "T");
        for (uint64_t start_pc : state->cur_interval_start_pc) {
            auto& cur_bblk = state->startpc2bbv[start_pc];
            fprintf(state->out, ":%" PRIu64 ":%" PRIu64 " ", cur_bblk.id,
                    cur_bblk.enter_num * cur_bblk.icount);
            cur_bblk.enter_num = 0;
        }
        fprintf(state->out, "\n");
        state->cur_interval_start_pc.clear();
        state->cur_interval_count = 0;
    }
}

void bbv_stop(void* opaque) {
    BbvState* state = static_cast<BbvState*>(opaque);
    if (state->interval_num < 1000) {
        fprintf(stderr, "warn:only collect %" PRIu64 " interval,A good rule of thumb is\n"
                        "to make sure to use at least 1,000 intervals\n"
                        "in order for the clustering algorithm to be\n"
                        "able to find a good partition of the intervals.\n",
                state->interval_num);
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
    BbvState* state = new BbvState();
    state->info = info;
    state->begin_after_ibar0x40 = false;
    state->begin_collect = false;
    std::string bbv_file_name("bbv.txt");
    std::string bblk_file_name("bblk.txt");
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
            } else if (key == "bblk") {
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
    state->out = open_file(bbv_file_name, "w");
    if (!state->out) {
        delete state;
        return -1;
    }
    FILE* bblk_file = open_file(bblk_file_name, "r");
    if (!bblk_file) {
        fclose(state->out);
        delete state;
        return -1;
    }
    char buffer[1024];
    while (fgets(buffer, sizeof(buffer), bblk_file)) {
        BbvInfo cur_bblk = {0, 0, 0, 0};
        if (sscanf(buffer, "id:%" SCNu64 ", pc:%" SCNx64 ", bb_insn_num:%" SCNu64,
                   &cur_bblk.id, &cur_bblk.start_pc, &cur_bblk.icount) == 3) {
            state->startpc2bbv[cur_bblk.start_pc] = cur_bblk;
        }
    }
    fclose(bblk_file);
    ops->opaque = state;
    ops->end = bbv_end;
    ops->stop = bbv_stop;
    return 0;
}
