/* Short deterministic llama.cpp b6500 probes for text and image inputs.
 * Compile the same source against the CPU and CUDA builds. */
#include <llama.h>
#include <mtmd-helper.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

static void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "Inference failed at %s\n", what);
        std::exit(1);
    }
}

#include "prefill.h"

static int image_prompt(llama_context* ctx, llama_model* model, const char* projector, const char* image) {
    auto options = mtmd_context_params_default();
    options.n_threads = 1;
    options.use_gpu = llama_supports_gpu_offload();
    mtmd::context_ptr vision(mtmd_init_from_file(projector, model, options));
    check(bool(vision), "vision encoder");
    mtmd::bitmap_ptr bitmap(mtmd_helper_bitmap_init_from_file(vision.get(), image));
    check(bool(bitmap), "image");
    std::string prompt = std::string("<|im_start|>User:") + mtmd_default_marker() + "What animal is this?<end_of_utterance>\nAssistant:";
    mtmd_input_text text{prompt.c_str(), true, true};
    const mtmd_bitmap* pixels = bitmap.get();
    mtmd::input_chunks_ptr chunks(mtmd_input_chunks_init());
    check(!mtmd_tokenize(vision.get(), chunks.get(), &text, &pixels, 1), "image tokens");
    llama_pos end = 0;
    std::printf("Image prompt tokens=%zu\n", mtmd_helper_get_n_tokens(chunks.get()));
    check(!mtmd_helper_eval_chunks(vision.get(), ctx, chunks.get(), 0, 0, llama_n_batch(ctx),
                                   true, &end),
          "image prefill");
    return end;
}

static std::string journey() {
    std::string text;
    for (const char* city : {"London", "Paris", "Rome", "Oslo",
                             "Madrid", "Lima", "Tokyo", "Vienna"}) {
        text += " On the way to ";
        text += city;
        text += ", the children looked out of the train window. They drew a map of the streets "
                "and wrote the names of the countries in a little blue book.\n";
    }
    return text;
}

static std::vector<llama_token> tokenize(const llama_vocab* vocab,
                                         const std::string& text, bool bos) {
    std::vector<llama_token> tokens(text.size() + 8);
    int n = llama_tokenize(vocab, text.data(), text.size(), tokens.data(),
                           tokens.size(), bos, true);
    check(n > 0, "tokenization");
    tokens.resize(n);
    return tokens;
}

static llama_token greedy(llama_context* ctx, const llama_vocab* vocab, int row) {
    const float* logits = llama_get_logits_ith(ctx, row);
    int count = llama_vocab_n_tokens(vocab);
    check(logits && std::all_of(logits, logits + count, [](float x) { return std::isfinite(x); }),
          "finite logits");
    return std::max_element(logits, logits + count) - logits;
}

static std::vector<llama_token> shared_prefix(const llama_vocab* vocab) {
    return tokenize(vocab, journey() + journey(), true);
}

struct Request {
    int slot, start, stop;
    std::vector<llama_token> input;
    std::vector<llama_token> output;
    llama_pos pos = 0;
    int row = -1;

    int steps() const {
        return stop - start;
    }
};

static std::vector<Request> request_plan(const llama_vocab* vocab) {
    return {
        {1, 0, 4, tokenize(vocab, " The capital of France is", false), {}},
        {2, 0, 1, tokenize(vocab, " On their next trip they wanted to see", false), {}},
        {3, 0, 3, tokenize(vocab, journey() + " The conductor counted one, two,", false), {}},
        {2, 1, 3, tokenize(vocab, " They wrote in a little book. Its color was", false), {}},
    };
}

static int text_prompt(llama_context* ctx, const llama_vocab* vocab, bool long_context,
                       const Request* request, PrefillTrace& trace) {
    std::vector<llama_token> tokens;
    if (request) {
        // Preserve the token boundary used for the separate KV prefix.
        tokens = shared_prefix(vocab);
        tokens.insert(tokens.end(), request->input.begin(), request->input.end());
    } else {
        std::string prompt = long_context ? journey() : "";
        tokens = tokenize(vocab, prompt + " The capital of France is", true);
    }
    int n = tokens.size();
    check(!long_context || n > 256, "multi-batch prompt");
    trace.prompt(tokens.data(), n);
    std::printf("Text prompt tokens=%d\n", n);
    check(!llama_decode(ctx, llama_batch_get_one(tokens.data(), n)), "text prefill");
    return n;
}

// Keep the prefix in sequence 0. User 1 leaves after one step and
// user 3 takes its slot while the other two requests continue decoding.
static void continuous_batch(llama_context* ctx, const llama_vocab* vocab) {
    auto requests = request_plan(vocab);
    auto prefix = shared_prefix(vocab);
    check(prefix.size() > 512, "long shared prefix");
    check(!llama_decode(ctx, llama_batch_get_one(prefix.data(), prefix.size())), "shared prefill");
    auto mem = llama_get_memory(ctx);
    auto batch = llama_batch_init(llama_n_batch(ctx), 0, 1);
    for (int step = 0;; ++step) {
        batch.n_tokens = 0;
        for (auto& r : requests) {
            r.row = -1;
            if (step < r.start || step >= r.stop) {
                continue;
            }
            auto add = [&](llama_token token) {
                check(unsigned(batch.n_tokens) < llama_n_batch(ctx), "batch capacity");
                int i = batch.n_tokens++;
                batch.token[i] = token;
                batch.pos[i] = r.pos++;
                batch.n_seq_id[i] = 1;
                batch.seq_id[i][0] = r.slot;
                batch.logits[i] = false;
            };
            if (step == r.start) {
                check(llama_memory_seq_pos_max(mem, r.slot) == -1, "empty slot");
                llama_memory_seq_cp(mem, 0, r.slot, -1, -1);
                r.pos = prefix.size();
                check(llama_memory_seq_pos_max(mem, r.slot) == r.pos - 1, "prefix copy");
                for (auto token : r.input) {
                    add(token);
                }
            } else {
                add(r.output.back());
            }
            r.row = batch.n_tokens - 1;
            batch.logits[r.row] = true;
        }
        if (!batch.n_tokens) {
            break;
        }
        check(!llama_decode(ctx, batch), "continuous batch");
        for (auto& r : requests) {
            if (r.row >= 0) {
                check(llama_memory_seq_pos_max(mem, r.slot) == r.pos - 1, "request KV growth");
                r.output.push_back(greedy(ctx, vocab, r.row));
                if (step + 1 == r.stop) {
                    check(llama_memory_seq_rm(mem, r.slot, -1, -1), "free slot");
                }
            }
        }
    }
    llama_batch_free(batch);
    int id = 0;
    for (const auto& r : requests) {
        check(int(r.output.size()) == r.steps(), "request length");
        // Rebuild the new occupant from scratch on both backends to
        // catch stale KV entries. Also check the other requests on CPU.
        if (r.start || !llama_supports_gpu_offload()) {
            llama_memory_clear(mem, true);
            auto tokens = prefix;
            tokens.insert(tokens.end(), r.input.begin(), r.input.end());
            for (auto token : r.output) {
                check(!llama_decode(ctx, llama_batch_get_one(tokens.data(), tokens.size())),
                      "isolated decode");
                check(token == greedy(ctx, vocab, -1), "isolated token");
                tokens.assign(1, token);
            }
        }
        for (size_t i = 0; i < r.output.size(); ++i) {
            std::printf("Greedy step=%zu request=%d token=%d\n", i, id, r.output[i]);
        }
        ++id;
    }
    std::printf("Batch passed prefix=%zu requests=%d reused=1\n", prefix.size(), id);
}

static void generate(llama_context* ctx, const llama_vocab* vocab, int n, int steps,
                     PrefillTrace& trace) {
    std::string result;
    for (int step = 0; step < steps; ++step) {
        if (step == 3 && steps == 6) {
            // Append another question without rebuilding the prefix.
            auto tokens = tokenize(vocab, " and the capital of Italy is", false);
            check(!llama_decode(ctx, llama_batch_get_one(tokens.data(), tokens.size())), "second turn");
            n += tokens.size();
            std::printf("KV prefix reused at position=%d\n", n + step);
        }
        check(llama_memory_seq_pos_max(llama_get_memory(ctx), 0) == n + step - 1, "KV growth");
        llama_token token = greedy(ctx, vocab, -1);
        std::printf("Greedy step=%d token=%d\n", step, token);
        char part[256];
        int len = llama_token_to_piece(vocab, token, part, sizeof(part), 0, true);
        check(len >= 0, "token piece");
        result.append(part, len);
        if (step + 1 < steps) {
            trace.prompt(&token, 1);
            check(!llama_decode(ctx, llama_batch_get_one(&token, 1)), "decode");
        }
    }
    std::printf("Generated [%s]\n", result.c_str());
}

int main(int argc, char** argv) {
    std::setbuf(stdout, nullptr);
    bool batch = argc == 4 && !std::strcmp(argv[3], "--batch");
    bool isolated = argc == 7 && !std::strcmp(argv[5], "--request");
    bool capture = (argc == 5 || isolated) && !std::strcmp(argv[3], "--prefill");
    bool image = argc == 4 && !batch;
    bool long_context = argc == 3 || batch || capture;
    check(argc == 2 || image || long_context,
          "expected MODEL [f16|q4|q8 [--prefill FILE [--request N]|--batch]|PROJECTOR IMAGE]");
    llama_backend_init();
    auto mp = llama_model_default_params();
    mp.n_gpu_layers = llama_supports_gpu_offload() ? 999 : 0;
    llama_model* model = llama_model_load_from_file(argv[1], mp);
    check(model, "model");
    const llama_vocab* vocab = llama_model_get_vocab(model);
    auto cp = llama_context_default_params();
    cp.n_ctx = batch || isolated ? 2048 : 1024;
    cp.n_batch = 1024;
    if (batch || isolated) {
        cp.n_seq_max = 4;
        cp.kv_unified = true;
    }
    cp.n_ubatch = 128;
    cp.n_threads = cp.n_threads_batch = 1;
    if (long_context) {
        std::string mode = argv[2];
        check(mode == "q4" || mode == "q8" || mode == "f16", "KV format");
        cp.type_k = cp.type_v = mode == "q4" ? GGML_TYPE_Q4_0 : mode == "q8" ? GGML_TYPE_Q8_0
                                                                             : GGML_TYPE_F16;
    }
    PrefillTrace trace;
    if (capture) {
        trace.start(cp, argv[4]);
    }
    cp.flash_attn_type = LLAMA_FLASH_ATTN_TYPE_ENABLED;
    llama_context* ctx = llama_init_from_model(model, cp);
    check(ctx, "context");
    if (batch) {
        continuous_batch(ctx, vocab);
    } else {
        const auto plan = isolated ? request_plan(vocab) : std::vector<Request>{};
        const Request* request = nullptr;
        if (isolated) {
            unsigned id = argv[6][0] - '0';
            check(std::strlen(argv[6]) == 1 && id < plan.size(), "request number");
            request = &plan[id];
            std::printf("Isolated request=%u steps=%d\n", id, request->steps());
        }
        int n = image ? image_prompt(ctx, model, argv[2], argv[3]) : text_prompt(ctx, vocab, long_context, request, trace);
        int steps = request ? request->steps() : capture    ? 1
                                             : long_context ? 6
                                                            : 3;
        generate(ctx, vocab, n, steps, trace);
        trace.finish();
    }
    llama_free(ctx);
    llama_model_free(model);
    llama_backend_free();
    std::puts("Inference passed");
}
