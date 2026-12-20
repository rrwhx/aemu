/* Offline SM100 execution with the recorded GPU virtual addresses.
 * No host CUDA context, guest page tables or original CUBIN are needed. */
#include "qemu/osdep.h"
#include "aemu/cuda.h"
#include "hw/accel/b200/capture.h"
#include <fenv.h>

typedef struct Region {
    uint64_t addr;
    uint32_t size;
    DMAAccess access;
    uint8_t *initial, *data, *expected;
} Region;

typedef struct Replay {
    Region* regions;
    unsigned count;
    size_t bytes, written;
    B200Outcome expected;
} Replay;

static bool read_grid(FILE* fp, B200* s, Replay* r) {
    uint32_t count;
    if (!b200_read_snapshot(fp, s, &r->expected, &count)) {
        return false;
    }
    r->regions = calloc(count, sizeof(*r->regions));
    if (!r->regions) {
        return false;
    }
    uint64_t last = 0;
    for (unsigned i = 0; i < count; i++) {
        Region* p = &r->regions[i];
        if (!b200_read_region(fp, &p->addr, &p->size, &p->access) ||
            (i && p->addr <= last)) {
            return false;
        }
        last = p->addr + (p->size - 1);
        bool writable = p->access & DMA_WRITE;
        size_t bytes = p->size * (writable ? 2 : 1);
        if (bytes > B200_CAPTURE_MAX_BYTES - r->bytes) {
            return false;
        }
        p->initial = malloc(bytes + (writable ? p->size : 0));
        if (!p->initial) {
            return false;
        }
        r->count++;
        if (fread(p->initial, 1, bytes, fp) != bytes) {
            return false;
        }
        r->bytes += bytes;
        p->data = p->initial;
        if (writable) {
            p->expected = p->initial + p->size;
            p->data = p->initial + bytes;
            r->written += p->size;
        }
    }
    return fgetc(fp) == EOF && !ferror(fp);
}

static uint8_t* replay_map(void* opaque, uint64_t addr, unsigned bytes,
                           DMAAccess access, GpuMapping* range) {
    Replay* r = opaque;
    unsigned lo = 0, hi = r->count;
    while (lo < hi) {
        unsigned i = lo + (hi - lo) / 2;
        Region* p = &r->regions[i];
        if (addr < p->addr) {
            hi = i;
        } else if (addr - p->addr >= p->size) {
            lo = i + 1;
        } else {
            unsigned off = addr - p->addr;
            if (bytes > p->size - off || (p->access & access) != access) {
                break;
            }
            if (range) {
                *range = (GpuMapping){p->addr, p->data, p->size};
            }
            return p->data + off;
        }
    }
    return NULL;
}

static bool verify_grid(const B200* s, const Replay* r) {
    B200Outcome got = b200_outcome(s);
    const B200Outcome* ref = &r->expected;
    if (got.status != ref->status || got.error != ref->error || got.detail != ref->detail ||
        got.fault != ref->fault || got.pc != ref->pc || got.warp != ref->warp ||
        got.lo != ref->lo || got.hi != ref->hi || got.steps != ref->steps) {
        fprintf(stderr, "aemu-cuda: outcome mismatch, error=%u detail=%#x pc=%#" PRIx64 " warp=%u fault=%#" PRIx64 " steps=%" PRIu64 " expected error=%u detail=%#x pc=%#" PRIx64 " warp=%u fault=%#" PRIx64 " steps=%" PRIu64 "\n", got.error, got.detail, got.pc, got.warp, got.fault,
                got.steps, ref->error, ref->detail, ref->pc, ref->warp, ref->fault, ref->steps);
        return false;
    }
    for (unsigned i = 0; i < r->count; i++) {
        const Region* p = &r->regions[i];
        if (!p->expected || !memcmp(p->data, p->expected, p->size)) {
            continue;
        }
        for (unsigned j = 0; j < p->size; j++) {
            if (p->data[j] != p->expected[j]) {
                fprintf(stderr, "aemu-cuda: output mismatch at %#" PRIx64 ", got %#04x expected %#04x\n",
                        p->addr + j, p->data[j], p->expected[j]);
                return false;
            }
        }
    }
    return true;
}

static bool replay_grid(B200* s, Replay* r, unsigned repeat) {
    uint64_t elapsed = 0;
    s->map_gpu = replay_map;
    s->opaque = r;
    for (unsigned n = 0; n < repeat; n++) {
        for (unsigned i = 0; i < r->count; i++) {
            Region* p = &r->regions[i];
            if (p->expected) {
                memcpy(p->data, p->initial, p->size);
            }
        }
        uint64_t start = host_monotonic_ns();
        if (!b200_replay_start(s)) {
            fprintf(stderr, "aemu-cuda: invalid grid or failed dispatch\n");
            return false;
        }
        while (accel_run(&s->parent)) {
        }
        elapsed += host_monotonic_ns() - start;
        if (!verify_grid(s, r)) {
            return false;
        }
    }
    printf("Replay matched entry=%#" PRIx64 " regions=%u checked_bytes=%zu steps=%" PRIu64
           " repeat=%u host_ns=%" PRIu64,
           s->grid.entry, r->count, r->written,
           r->expected.steps, repeat, elapsed);
    if (r->expected.status == AEMU_ACCEL_FAULT) {
        printf(" reproduced error=%u detail=%#x pc=%#" PRIx64 " warp=%u"
               " instruction=%016" PRIx64 "%016" PRIx64 " fault=%#" PRIx64,
               r->expected.error, r->expected.detail, s->pc, s->warp_id,
               s->hi, s->lo, r->expected.fault);
        if (s->cta) {
            printf(" cta=%u,%u,%u", s->cta->id[0], s->cta->id[1], s->cta->id[2]);
        }
    }
#ifdef CONFIG_STAT
    b200_print_profile(stdout, &s->profile);
#else
    putchar('\n');
#endif
    return true;
}

int aemu_cuda_replay(const char* path, unsigned repeat) {
    if (!path || !repeat) {
        return 2;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        perror(path);
        return 1;
    }
    Replay r = {0};
    B200* s = calloc(1, sizeof(*s));
    bool ok = false;
    if (s) {
        accel_init(&s->parent, &b200_ops, NULL, NULL);
        accel_reset(&s->parent);
        if (read_grid(fp, s, &r)) {
            fenv_t saved;
            fegetenv(&saved);
            fesetenv(FE_DFL_ENV);
            ok = replay_grid(s, &r, repeat);
            fesetenv(&saved);
        } else {
            fprintf(stderr, "aemu-cuda: invalid or incomplete grid capture: %s\n", path);
        }
        accel_cleanup(&s->parent);
        free(s);
    } else {
        fprintf(stderr, "aemu-cuda: cannot allocate replay engine\n");
    }
    fclose(fp);
    for (unsigned i = 0; i < r.count; i++) {
        free(r.regions[i].initial);
    }
    free(r.regions);
    return ok ? 0 : 1;
}
