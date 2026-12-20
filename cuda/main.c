/* Inspect native CUDA modules or launch one entry with scalar and buffer arguments. */
#include "aemu/cuda.h"
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void usage(FILE* out) {
    fputs("Usage: aemu-cuda MODULE [--list | --coverage]\n"
          "       aemu-cuda MODULE --run NAME [--grid X[,Y,Z]] [--block X[,Y,Z]]\n"
          "                 [--shared BYTES] [--arg VALUE]... [--capture FILE]\n"
          "       aemu-cuda --replay FILE [--repeat N]\n"
          "MODULE is a linked SM100 CUBIN or a fatbin with native SM100 code.\n"
          "For PTX, set AEMU_CUDA_PTXAS to the absolute path of ptxas.\n"
          "Arguments in kernel order: u32=N, u64=N, f32=F, in=FILE or out=BYTES:FILE.\n"
          "Grid and block dimensions default to 1. Output buffers start at zero.\n"
          "Capture one self-contained grid in a new file. Replay checks its outcome and writes.\n",
          out);
}

static void check(CUresult rc) {
    if (rc) {
        const char* name;
        cuGetErrorName(rc, &name);
        fprintf(stderr, "aemu-cuda: %s %s\n", name, aemu_cuda_diagnostic());
        exit(1);
    }
}

static void invalid(const char* s) {
    fprintf(stderr, "aemu-cuda: invalid argument '%s'\n", s);
    exit(2);
}

static uint64_t number(const char* s, uint64_t max, char** end) {
    char* p;
    errno = 0;
    unsigned long long n = strtoull(s, &p, 0);
    if (errno || s[0] == '-' || s == p || n > max || (!end && *p)) {
        invalid(s);
    }
    if (end) {
        *end = p;
    }
    return n;
}

static void dimensions(const char* s, unsigned dims[3]) {
    for (unsigned i = 0; i < 3; ++i) {
        char* end;
        dims[i] = number(s, UINT32_MAX, &end);
        if (!dims[i] || (*end && (*end != ',' || i == 2))) {
            invalid(s);
        }
        if (!*end) {
            return;
        }
        s = end + 1;
    }
}

typedef struct Argument {
    uint64_t value;
    const char* output;
    size_t size;
} Argument;

static void parse_arg(Argument* arg, size_t width, const char* value) {
    if (!strncmp(value, "u32=", 4) && width == 4) {
        arg->value = number(value + 4, UINT32_MAX, NULL);
    } else if (!strncmp(value, "u64=", 4) && width == 8) {
        arg->value = number(value + 4, UINT64_MAX, NULL);
    } else if (!strncmp(value, "f32=", 4) && width == 4) {
        char* end;
        float f = strtof(value + 4, &end);
        if (*end || end == value + 4) {
            invalid(value);
        }
        memcpy(&arg->value, &f, sizeof(f));
    } else if (!strncmp(value, "in=", 3) && width == 8) {
        FILE* file = fopen(value + 3, "rb");
        if (!file || fseek(file, 0, SEEK_END) || ftell(file) <= 0) {
            invalid(value);
        }
        size_t size = ftell(file);
        rewind(file);
        check(cuMemAlloc(&arg->value, size));
        void* data = malloc(size);
        if (!data || fread(data, 1, size, file) != size || fclose(file)) {
            invalid(value);
        }
        check(cuMemcpyHtoD(arg->value, data, size));
        free(data);
    } else if (!strncmp(value, "out=", 4) && width == 8) {
        char* end;
        arg->size = number(value + 4, SIZE_MAX, &end);
        if (!arg->size || *end != ':' || !end[1]) {
            invalid(value);
        }
        arg->output = end + 1;
        check(cuMemAlloc(&arg->value, arg->size));
        check(cuMemsetD8(arg->value, 0, arg->size));
    } else {
        invalid(value);
    }
}

/* Check after capture, when even an originally dangling symlink can
 * resolve to the recording. Opening such an output with "wb" loses it. */
static bool is_capture(const char* output) {
    const char* path = getenv("AEMU_B200_CAPTURE");
    struct stat a, b;
    return path && !stat(path, &a) && !stat(output, &b) &&
           a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

static void run(CUmodule mod, int argc, char** argv) {
    CUfunction f;
    check(cuModuleGetFunction(&f, mod, argv[0]));
    unsigned grid[3] = {1, 1, 1}, block[3] = {1, 1, 1}, shared = 0;
    Argument* values = calloc(argc, sizeof(*values));
    void** args = calloc(argc, sizeof(*args));
    if (!values || !args) {
        check(CUDA_ERROR_OUT_OF_MEMORY);
    }
    size_t count = 0, offset, size;
    bool capture = false;
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 == argc) {
            invalid(argv[i]);
        }
        const char* s = argv[i + 1];
        if (!strcmp(argv[i], "--grid")) {
            dimensions(s, grid);
        } else if (!strcmp(argv[i], "--block")) {
            dimensions(s, block);
        } else if (!strcmp(argv[i], "--shared")) {
            shared = number(s, UINT32_MAX, NULL);
        } else if (!strcmp(argv[i], "--capture")) {
            if (capture || !*s || setenv("AEMU_B200_CAPTURE", s, 1) || setenv("AEMU_B200_GRID", "1", 1)) {
                invalid(s);
            }
            capture = true;
        } else if (!strcmp(argv[i], "--arg")) {
            check(cuFuncGetParamInfo(f, count, &offset, &size));
            parse_arg(&values[count], size, s);
            args[count] = &values[count].value;
            count++;
        } else {
            invalid(argv[i]);
        }
    }
    if (!cuFuncGetParamInfo(f, count, &offset, &size)) {
        invalid("missing kernel argument");
    }
    check(cuLaunchKernel(f, grid[0], grid[1], grid[2], block[0], block[1], block[2],
                         shared, NULL, args, NULL));
    if (capture && !aemu_cuda_capture_saved()) {
        exit(1);
    }
    for (unsigned i = 0; i < count; ++i) {
        Argument* v = &values[i];
        if (v->output) {
            if (is_capture(v->output)) {
                fprintf(stderr, "aemu-cuda: output aliases capture file: %s\n", v->output);
                exit(1);
            }
            void* data = malloc(v->size);
            check(cuMemcpyDtoH(data, v->value, v->size));
            FILE* file = fopen(v->output, "wb");
            if (!file || fwrite(data, 1, v->size, file) != v->size || fclose(file)) {
                perror(v->output);
                exit(1);
            }
            free(data);
        }
    }
    free(values);
    free(args);
}

static void list(CUmodule mod, bool coverage) {
    unsigned index = 0, count = 0;
    const char* name;
    size_t all = 0, known = 0;
    while (!aemu_cuda_entry(mod, &index, &name)) {
        CUfunction f;
        check(cuModuleGetFunction(&f, mod, name));
        unsigned shared;
        size_t params, n, decoded;
        check(aemu_cuda_inspect(f, &params, &n, coverage ? &decoded : NULL, &shared));
        printf("[%u] %s params=%zu shared=%u", index - 1, name, params, shared);
        if (coverage) {
            printf(" decoded=%zu/%zu", decoded, n);
            known += decoded;
            all += n;
        }
        putchar('\n');
        count++;
    }
    printf("kernels=%u", count);
    if (coverage) {
        printf(" static-decode=%zu/%zu (%.2f%%)", known, all, all ? 100.0 * known / all : 0);
    }
    putchar('\n');
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        usage(stdout);
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--replay")) {
        if (argc != 3 && (argc != 5 || strcmp(argv[3], "--repeat"))) {
            usage(stderr);
            return 2;
        }
        unsigned repeat = argc == 3 ? 1 : number(argv[4], UINT32_MAX, NULL);
        if (!repeat) {
            invalid(argv[4]);
        }
        return aemu_cuda_replay(argv[2], repeat);
    }
    bool launch = argc >= 4 && !strcmp(argv[2], "--run");
    bool coverage = argc == 3 && !strcmp(argv[2], "--coverage");
    if (argc < 2 || (!launch && !coverage && argc != 2 &&
                     (argc != 3 || strcmp(argv[2], "--list")))) {
        usage(stderr);
        return 2;
    }
    CUcontext ctx;
    CUmodule mod;
    check(cuInit(0));
    check(cuCtxCreate(&ctx, 0, 0));
    check(cuModuleLoad(&mod, argv[1]));
    if (launch) {
        run(mod, argc - 3, argv + 3);
    } else {
        list(mod, coverage);
    }
    check(cuCtxDestroy(ctx));
    return 0;
}
