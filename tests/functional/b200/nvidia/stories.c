/* Use the unmodified llama2.c tokenizer, checkpoint loader and CPU reference.
 * Only the CUDA logits choose the generated tokens. */
#define TESTING
#include "run.c"
#include "stories.h"

int main(int argc, char** argv) {
    setbuf(stdout, NULL);
    Transformer cpu;
    Tokenizer tokenizer;
    build_transformer(&cpu, "stories260K.bin");
    Stories* gpu = stories_load(cpu.data, cpu.file_size);
    int vocab = cpu.config.vocab_size, limit = cpu.config.seq_len;
    build_tokenizer(&tokenizer, "tok512.bin", vocab);

    long count = limit;
    if (argc > 1) {
        char* end;
        count = strtol(argv[1], &end, 10);
        if (*end || count < 1 || count > limit) {
            fprintf(stderr, "usage: stories [MAX_NEW_TOKENS [PROMPT ...]]\n");
            return 1;
        }
    }
    char prompt[2048] = "";
    size_t used = 0;
    for (int i = 2; i < argc; i++) {
        int n = snprintf(prompt + used, sizeof(prompt) - used, "%s%s", i > 2 ? " " : "", argv[i]);
        if (n < 0 || (size_t)n >= sizeof(prompt) - used) {
            fprintf(stderr, "Prompt too long\n");
            return 1;
        }
        used += n;
    }
    int tokens[sizeof(prompt) + 3], length;
    encode(&tokenizer, prompt, 1, 0, tokens, &length);
    if (length < 1 || length - 1 + count > limit) {
        fprintf(stderr, "Prompt and generation exceed the %d-token context\n", limit);
        return 1;
    }

    printf("Stories260K prompt_tokens=%d max_new_tokens=%ld\n", length - 1, count);
    float actual[vocab], max_error = 0;
    int token = tokens[0], steps = 0;
    while (steps < length - 1 + count) {
        stories_step(gpu, token, steps, actual);
        float* ref = forward(&cpu, token, steps);
        for (int i = 0; i < vocab; i++) {
            float err = fabsf(actual[i] - ref[i]);
            if (!isfinite(err) || err > 1e-4f + 1e-5f * fabsf(ref[i])) {
                fprintf(stderr, "\nLogit mismatch at step %d id %d, GPU %.9g CPU %.9g\n",
                        steps, i, actual[i], ref[i]);
                return 1;
            }
            max_error = fmaxf(max_error, err);
        }
        int next = sample_argmax(actual, vocab);
        if (next != sample_argmax(ref, vocab)) {
            fprintf(stderr, "\nGreedy token mismatch at step %d\n", steps);
            return 1;
        }
        steps++;
        if (steps < length) {
            next = tokens[steps];
        }
        if (next == 1) {
            break;
        }
        safe_printf(decode(&tokenizer, token, next));
        token = next;
    }
    stories_free(gpu);
    free_tokenizer(&tokenizer);
    free_transformer(&cpu);
    printf("\nStories260K passed steps=%d logits=%d max_error=%.9g\n",
           steps, steps * vocab, max_error);
    return 0;
}
