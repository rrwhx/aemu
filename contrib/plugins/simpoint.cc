#include "common.h"

namespace {

struct SimpointState {
    const AemuPluginInfo* info;
    bool begin_after_ibar0x40;
    bool begin_collect;
    uint64_t interval_size = 1000000;
    uint64_t icount = 0;
    std::map<uint64_t, double> icount2weight;
    std::map<uint64_t, uint64_t> icount2id;
    std::string ckpt_save_path;
    bool dump_first_interval = false;
    double first_interval_weight = 0;
    uint64_t first_interval_id = 0;
};

void check_exit(const SimpointState* state) {
    if (state->icount2weight.empty() && !state->dump_first_interval) {
        fprintf(stderr, "all checkpoints have been dumped\n");
        fflush(NULL);
        exit(0);
    }
}

void save_interval(SimpointState* state, double weight, uint64_t id) {
    std::string path = state->ckpt_save_path + "/w" + std::to_string(weight) + "_" + std::to_string(id);
    int status = state->info->save_checkpoint(state->info->cpu, path.c_str());
    if (status) {
        fprintf(stderr, "cannot save checkpoint %s: %s\n", path.c_str(), strerror(-status));
        exit(EXIT_FAILURE);
    }
}

void simpoint_word(void* opaque, uint64_t, uint32_t word, unsigned) {
    SimpointState* state = static_cast<SimpointState*>(opaque);
    // Include the marker in the first interval, as the BBV plugins do.
    if (state->begin_after_ibar0x40 && !state->begin_collect) {
        if (word == LOONGARCH_IBAR_0X40) {
            state->begin_collect = true;
        } else {
            return;
        }
    }

    if (state->dump_first_interval && state->icount == 0) {
        fprintf(stderr, "simpoint dump first interval,weight=%lf,id=%" PRIu64 "\n",
                state->first_interval_weight, state->first_interval_id);
        save_interval(state, state->first_interval_weight, state->first_interval_id);
        state->dump_first_interval = false;
        check_exit(state);
    }

    auto weight = state->icount2weight.find(state->icount);
    if (weight != state->icount2weight.end()) {
        uint64_t id = state->icount2id[state->icount];
        fprintf(stderr, "simpoint dump checkpoint at icount=%" PRIu64 ",weight=%lf,id=%" PRIu64 "\n",
                state->icount, weight->second, id);
        save_interval(state, weight->second, id);
        state->icount2weight.erase(weight);
        state->icount2id.erase(state->icount);
        check_exit(state);
    }

    state->icount++;
}

void simpoint_stop(void* opaque) {
    delete static_cast<SimpointState*>(opaque);
}

} // namespace

int aemu_plugin_install_v4(const AemuPluginInfo* info, const char* args, AemuPluginCallbacks* ops) {
    if (!loongarch_plugin_info(info) || info->user_mode) {
        return -1;
    }
    SimpointState* state = new SimpointState();
    state->info = info;
    state->begin_after_ibar0x40 = false;
    state->begin_collect = false;
    std::string simpoints_file_name("simpoints");
    std::string weights_file_name("weights");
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
            } else if (key == "simpoints") {
                simpoints_file_name = value;
            } else if (key == "weights") {
                weights_file_name = value;
            } else if (key == "ibar0x40") {
                uint64_t number;
                if (parse_u64(value, &number)) {
                    state->begin_after_ibar0x40 = number != 0;
                }
            } else if (key == "path") {
                state->ckpt_save_path = value;
            } else {
                fprintf(stderr, "unknown option:%s\n", option.c_str());
            }
        }
    }

    FILE* simpoints_file = open_file(simpoints_file_name, "r");
    FILE* weights_file = open_file(weights_file_name, "r");
    if (!simpoints_file || !weights_file) {
        if (simpoints_file) {
            fclose(simpoints_file);
        }
        if (weights_file) {
            fclose(weights_file);
        }
        delete state;
        return -1;
    }

    uint64_t interval_num;
    double weight;
    uint64_t simpoints_id, weights_id;
    while (fscanf(simpoints_file, "%" SCNu64 " %" SCNu64, &interval_num, &simpoints_id) == 2) {
        if (fscanf(weights_file, "%lf %" SCNu64, &weight, &weights_id) != 2 ||
            simpoints_id != weights_id) {
            fprintf(stderr, "simpoints and weights do not match\n");
            fclose(simpoints_file);
            fclose(weights_file);
            delete state;
            return -1;
        }
        if (interval_num == 0) {
            // if the first interval is selected, no warmup is performed
            fprintf(stderr, "warn:simpoint select first interval,weight=%lf\n", weight);
            state->dump_first_interval = true;
            state->first_interval_weight = weight;
            state->first_interval_id = simpoints_id;
        } else {
            interval_num -= 1; // warmup inst num : simpoint inst num = 1 : 1
            state->icount2weight[interval_num * state->interval_size] = weight;
            state->icount2id[interval_num * state->interval_size] = simpoints_id;
        }
    }
    fclose(simpoints_file);
    fclose(weights_file);
    ops->opaque = state;
    ops->fetched_word = simpoint_word;
    ops->stop = simpoint_stop;
    return 0;
}
