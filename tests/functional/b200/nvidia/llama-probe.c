/* Optional llama.cpp b5046 probe. Record CUDA prefill and decode, then
 * replay with the CPU model. Both processes use the same x86-64 ABI. */
#include <ggml-backend.h>
#include <ggml-cpu.h>
#include <llama.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>

typedef struct Probe {
    FILE* file;
    bool capture, replay;
    unsigned tensors, products, routes, router_rows;
    size_t rows, mismatches, element_diffs;
    int context;
    const struct ggml_tensor* previous;
    float* previous_data;
} Probe;

typedef struct Record {
    char name[GGML_MAX_NAME];
    int32_t op, weight_type;
    int64_t width;
    int64_t ne[GGML_MAX_DIMS];
} Record;

static void require(bool ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "llama-probe failed at %s\n", what);
        exit(1);
    }
}

static void transfer(Probe* p, void* data, size_t size) {
    size_t n = p->capture ? fwrite(data, 1, size, p->file) : fread(data, 1, size, p->file);
    require(n == size, "tensor stream");
}

static float* values(Probe* p, const struct ggml_tensor* t) {
    size_t size = ggml_nbytes(t);
    float* data = malloc(size);
    require(data != NULL, "allocation");
    if (p->capture) {
        ggml_backend_tensor_get(t, data, 0, size);
    }
    transfer(p, data, size);
    return data;
}

/* Shared tolerance with the direct MMVQ product check. */
static bool mismatch(double expected, double actual) {
    return !isfinite(expected) || !isfinite(actual) ||
           fabs(expected - actual) > fmax(2e-5, 2e-5 * fabs(expected));
}

static void compare(Probe* p, bool checked, const struct ggml_tensor* t, const float* actual) {
    const float* ref = t->data;
    size_t n = ggml_nelements(t), differences = 0;
    double norm = 0, error = 0, maximum = 0, peak = 0;
    size_t worst = 0;
    for (size_t i = 0; i < n; i++) {
        double delta = (double)actual[i] - ref[i];
        require(isfinite(delta), "non-finite value");
        if (fabs(delta) > maximum) {
            maximum = fabs(delta);
            worst = i;
        }
        peak = fmax(peak, fabs(ref[i]));
        differences += mismatch(ref[i], actual[i]);
        norm += (double)ref[i] * ref[i];
        error += delta * delta;
    }
    double relative = sqrt(error / fmax(norm, 1e-30));
    printf("%s %s rel_l2=%.8g max_abs=%.8g peak=%.8g index=%zu ref=%.9g cuda=%.9g element_diffs=%zu\n",
           ggml_op_desc(t), t->name, relative, maximum, peak, worst, ref[worst], actual[worst],
           differences);
    if (!p->replay || checked) {
        return; /* A separate reference checks CUDA-specific arithmetic. */
    }
    p->element_diffs += differences;
    if (!differences) {
        return;
    }
    /* Multi-position RoPE can cancel close operands. FP16 Flash
     * Attention also changes reduction order. Report the original
     * element count and enforce separate norm and outlier limits. */
    if (p->context > 1 && (t->op == GGML_OP_FLASH_ATTN_EXT || t->op == GGML_OP_ROPE)) {
        double tolerance = t->op == GGML_OP_ROPE ? 2e-5 : 0.01;
        if (relative <= tolerance && maximum <= fmax(2e-5, 4 * tolerance * peak)) {
            return;
        }
    }
    fprintf(stderr, "replay mismatch at %s, %zu elements\n", t->name, differences);
    p->mismatches += differences;
}

static int top(const char* label, const float* logits, int n) {
    int best[8];
    for (int k = 0; k < 8; k++) {
        best[k] = -1;
    }
    for (int i = 0; i < n; i++) {
        int id = i;
        for (int k = 0; k < 8 && id >= 0; k++) {
            int old = best[k];
            if (old < 0 || logits[id] > logits[old]) {
                best[k] = id;
                id = old;
            }
        }
    }
    printf("%s", label);
    for (int k = 0; k < 8 && best[k] >= 0; k++) {
        printf(" %d=%.8g", best[k], logits[best[k]]);
    }
    putchar('\n');
    return best[0];
}

#include "llama-reference.h"

/* b5046 emits router probabilities immediately before the first
 * expert product. Check the captured top-k set independently of the
 * CPU backend's argsort, accepting either ordering for equal scores. */
static void check_router(Probe* p, const int32_t* ids, int tokens, int used, int experts) {
    const struct ggml_tensor* router = p->previous;
    if (!router || router->op != GGML_OP_SOFT_MAX ||
        strncmp(router->name, "ffn_moe_probs-", strlen("ffn_moe_probs-"))) {
        return;
    }
    require(router->ne[0] == experts && ggml_nrows(router) == tokens, "router shape");
    for (int row = 0; row < tokens; row++) {
        const float* scores = p->previous_data + row * experts;
        const int32_t* top = ids + row * used;
        float threshold = scores[top[used - 1]];
        for (int i = 1; i < used; i++) {
            require(scores[top[i - 1]] >= scores[top[i]], "router order");
        }
        double sum = 0;
        for (int e = 0; e < experts; e++) {
            require(scores[e] >= 0 && scores[e] <= 1, "router probability");
            sum += scores[e];
            if (scores[e] > threshold) {
                int i = 0;
                while (i < used && top[i] != e) {
                    ++i;
                }
                require(i < used, "router top-k");
            }
        }
        require(fabs(sum - 1) < 1e-5, "router probability sum");
    }
    p->router_rows += tokens;
}

/* MMID groups selected token rows by expert before launching GEMMs.
 * Replay the same groups against the CPU weights so each group takes the
 * same MMVQ/MMQ path, even when CPU routing chose different experts. */
static void expert_products(Probe* p, const struct ggml_tensor* t, const float* input,
                            const float* output) {
    const struct ggml_tensor *a = t->src[0], *b = t->src[1], *ids = t->src[2];
    int experts = a->ne[2], used = ids->ne[0], tokens = ids->ne[1];
    require(ids->type == GGML_TYPE_I32 && used == t->ne[1] && tokens == t->ne[2] &&
                b->ne[2] == tokens && (b->ne[1] == 1 || b->ne[1] == used) &&
                experts >= used && used > 0,
            "expert dimensions");
    int32_t* index = calloc(used * tokens, sizeof(*index));
    require(index != NULL, "expert IDs");
    for (int j = 0; j < tokens; j++) {
        for (int i = 0; i < used; i++) {
            int32_t* id = &index[j * used + i];
            if (p->capture) {
                ggml_backend_tensor_get(ids, id, j * ids->nb[1] + i * ids->nb[0], sizeof(*id));
            }
            transfer(p, id, sizeof(*id));
            if (p->replay) {
                int32_t host;
                ggml_backend_tensor_get(ids, &host, j * ids->nb[1] + i * ids->nb[0], sizeof(host));
                require(*id == host, "expert selection");
            }
            require(*id >= 0 && *id < experts, "expert ID");
            for (int k = 0; k < i; k++) {
                require(*id != index[j * used + k], "duplicate expert");
            }
        }
    }
    if (p->replay) {
        check_router(p, index, tokens, used, experts);
    }
    p->routes += used * tokens;
    if (!p->capture) {
        size_t xsize = b->ne[0] * sizeof(float), ysize = t->ne[0] * sizeof(float);
        float *x = malloc(tokens * xsize), *y = malloc(tokens * ysize);
        require(x && y, "expert scratch");
        for (int expert = 0; expert < experts; expert++) {
            int n = 0;
            for (int j = 0; j < used * tokens; j++) {
                if (index[j] == expert) {
                    int row = b->ne[1] == 1 ? j / used : j;
                    memcpy(x + n * b->ne[0], input + row * b->ne[0], xsize);
                    memcpy(y + n * t->ne[0], output + j * t->ne[0], ysize);
                    n++;
                }
            }
            if (n) {
                struct ggml_tensor matrix = *a;
                matrix.ne[2] = 1;
                matrix.data = (char*)a->data + expert * a->nb[2];
                printf("expert=%d ", expert);
                check_product(p, &matrix, x, y, n);
            }
        }
        free(x);
        free(y);
    }
    free(index);
}

static bool inspect(struct ggml_tensor* t, bool ask, void* user) {
    Probe* p = user;
    if (ask) {
        return t->type == GGML_TYPE_F32 && ggml_is_contiguous(t) && !ggml_is_empty(t) &&
               t->op != GGML_OP_NONE && t->op != GGML_OP_RESHAPE && t->op != GGML_OP_VIEW;
    }
    const struct ggml_tensor *a = t->src[0], *b = t->src[1];
    bool routed = t->op == GGML_OP_MUL_MAT_ID;
    bool product = (t->op == GGML_OP_MUL_MAT || routed) && supported(a->type) &&
                   b->type == GGML_TYPE_F32 && ggml_is_contiguous(b) &&
                   a->ne[0] == b->ne[0] && a->ne[1] == t->ne[0] &&
                   (routed || (ggml_is_matrix(a) && ggml_is_matrix(b) &&
                               ggml_nrows(b) == ggml_nrows(t)));
    Record expected = {.op = t->op, .width = product ? b->ne[0] : 0, .weight_type = product ? a->type : 0};
    snprintf(expected.name, sizeof(expected.name), "%s", t->name);
    memcpy(expected.ne, t->ne, sizeof(t->ne));
    Record record = expected;
    transfer(p, &record, sizeof(record));
    require(!memcmp(&record, &expected, sizeof(record)), "graph order, shape or operator");
    float* data = values(p, t);
    float* input = product ? values(p, b) : NULL;
    if (!p->capture) {
        require(ggml_backend_buffer_is_host(t->buffer), "CPU output");
        bool checked = product || dense_product(p, t, data) || check_gelu(p, t, data);
        compare(p, checked, t, data);
    }
    if (product) {
        if (routed) {
            expert_products(p, t, input, data);
        } else if (!p->capture) {
            check_product(p, a, input, data, ggml_nrows(b));
        }
        p->products++;
        p->rows += ggml_nelements(t);
    }
    /* In replay mode, feed the next CPU operation the captured result.
     * Report the difference before replacing the reference output. */
    if (p->replay) {
        ggml_backend_tensor_set(t, data, 0, ggml_nbytes(t));
        /* b5046 can overwrite a GELU input in place. Retain the last
         * observed tensor until its immediate consumer has run. */
        free(p->previous_data);
        p->previous = t;
        p->previous_data = data;
    } else {
        free(data);
    }
    free(input);
    p->tensors++;
    return true;
}

int main(int argc, char** argv) {
    bool standard = argc > 5 && !strcmp(argv[argc - 1], "--no-fa");
    if (standard) {
        argc--;
    }
    if ((argc != 5 && argc != 6) || (strcmp(argv[1], "capture") && strcmp(argv[1], "compare") &&
                                     strcmp(argv[1], "replay"))) {
        fprintf(stderr, "usage: llama-probe capture|compare|replay TRACE MODEL PROMPT [STEPS] [--no-fa]\n");
        return 2;
    }
    Probe p = {.capture = !strcmp(argv[1], "capture"), .replay = !strcmp(argv[1], "replay")};
    if (p.capture && !strcmp(argv[2], "/probe/trace")) {
        require(mkdir("/probe", 0755) == 0 &&
                    mount("probe", "/probe", "9p", 0, "trans=virtio,version=9p2000.L") == 0,
                "9p mount");
    }
    p.file = fopen(argv[2], p.capture ? "wb" : "rb");
    require(p.file != NULL, "trace file");
    ggml_backend_load_all();
    struct llama_model_params mp = llama_model_default_params();
    mp.n_gpu_layers = p.capture ? 99 : 0;
    struct llama_model* m = llama_model_load_from_file(argv[3], mp);
    require(m != NULL, "model");
    const struct llama_vocab* vocab = llama_model_get_vocab(m);
    llama_token tokens[256], recorded[256];
    int n = llama_tokenize(vocab, argv[4], strlen(argv[4]), tokens, 256, true, true);
    char* end = NULL;
    long steps = argc == 6 ? strtol(argv[5], &end, 10) : 0;
    require(!end || (end != argv[5] && !*end), "decode step count");
    require(n > 0 && n <= 256 && steps >= 0 && steps <= 256 - n, "context length");
    uint32_t header[] = {0x324d4c41, n, steps, standard};
    transfer(&p, header, sizeof(header));
    require(header[0] == 0x324d4c41 && header[1] == (unsigned)n && header[2] == steps && header[3] == standard,
            "trace header");
    memcpy(recorded, tokens, n * sizeof(*tokens));
    transfer(&p, recorded, n * sizeof(*tokens));
    require(!memcmp(tokens, recorded, n * sizeof(*tokens)), "input tokens");
    printf("prefill=%d steps=%ld\n", n, steps);
    struct llama_context_params cp = llama_context_default_params();
    cp.n_threads = cp.n_threads_batch = 1;
    cp.n_ctx = 256;
    cp.flash_attn = !standard;
    cp.cb_eval = inspect;
    cp.cb_eval_user_data = &p;
    struct llama_context* ctx = llama_init_from_model(m, cp);
    require(ctx != NULL, "context");
    int size = llama_vocab_n_tokens(vocab);
    llama_token next = 0;
    for (int step = 0; step <= steps; step++) {
        /* Drive the CPU with the recorded continuation, even if its
         * independent greedy choice would lead to a different sequence. */
        if (step) {
            transfer(&p, &next, sizeof(next));
            require(next >= 0 && next < size, "continuation token");
            tokens[n + step - 1] = next;
        }
        p.context = n + step;
        llama_token* input = step ? tokens + n + step - 1 : tokens;
        struct llama_batch batch = llama_batch_get_one(input, step ? 1 : n);
        require(!llama_decode(ctx, batch), "decode");
        require(llama_kv_self_seq_pos_max(ctx, 0) == n + step - 1 &&
                    llama_kv_self_used_cells(ctx) == n + step,
                "KV cache growth");
        float* logits = llama_get_logits_ith(ctx, -1);
        require(logits != NULL, "logits");
        if (!p.replay) {
            next = top(p.capture ? "CUDA" : "CPU", logits, size);
        }
        if (step && step == steps) {
            /* Rewind exactly one position, keeping the entire prefix.
             * Re-evaluating the same token must reproduce its logits. */
            float* saved = malloc(size * sizeof(*saved));
            require(saved != NULL, "saved logits");
            memcpy(saved, logits, size * sizeof(*saved));
            require(llama_kv_self_seq_rm(ctx, 0, n + step - 1, -1) &&
                        llama_kv_self_seq_pos_max(ctx, 0) == n + step - 2,
                    "KV cache rewind");
            require(!llama_decode(ctx, batch), "KV cache retry");
            logits = llama_get_logits_ith(ctx, -1);
            require(logits && !memcmp(logits, saved, size * sizeof(*saved)), "KV retry logits");
            free(saved);
            printf("KV replay passed position=%d logits=%d\n", n + step - 1, size);
        }
    }
    require(p.capture || (fgetc(p.file) == EOF && !ferror(p.file)), "end of trace");
    require(!fclose(p.file), "flush trace");
    require(p.products > 0, "no quantized products");
    if (p.replay && p.router_rows) {
        printf("router_rows=%u\n", p.router_rows);
    }
    printf("expert_routes=%u\n", p.routes);
    printf("tensors=%u products=%u rows=%zu element_diffs=%zu mismatches=%zu\n",
           p.tensors, p.products, p.rows, p.element_diffs, p.mismatches);
    free(p.previous_data);
    llama_free(ctx);
    llama_model_free(m);
    llama_backend_free();
    return p.mismatches != 0;
}
