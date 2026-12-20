/* Record one SM100 grid at the virtual memory boundary. No borrowed
 * mapping survives a device callback. Only the selected grid allocates. */
#include "qemu/osdep.h"
#include "capture.h"
#include <fcntl.h>
#include <unistd.h>

enum { PAGE_BYTES = 4096,
       BUCKETS = 16384 };

typedef struct Region {
    struct Region* next;
    uint64_t addr;
    uintptr_t backing; /* Identity for detecting remaps and aliases. */
    unsigned size;
    DMAAccess access;
    uint8_t* after;
    uint8_t before[];
} Region;

typedef struct B200Capture {
    Region* buckets[BUCKETS];
    Region** sorted;
    uint32_t count;
    uint64_t number;
    size_t bytes;
    char path[];
} B200Capture;

/* Dispatch numbers span all channels in the single-threaded scheduler.
 * The selected engine owns its capture until completion or reset. */
static uint64_t launch;

void b200_capture_begin(B200* s) {
    ++launch;
    const char* path = getenv("AEMU_B200_CAPTURE");
    if (!path || !*path) {
        return;
    }
    const char* id = getenv("AEMU_B200_GRID");
    uint64_t target = 1;
    if (id) {
        char* end;
        errno = 0;
        target = strtoull(id, &end, 10);
        if (errno || *id < '0' || *id > '9' || !target || *end) {
            if (launch == 1) {
                fprintf(stderr, "aemu-b200: AEMU_B200_GRID must be a positive grid number\n");
            }
            return;
        }
    }
    if (launch != target) {
        return;
    }
    size_t bytes = strlen(path) + 1;
    s->capture = calloc(1, sizeof(*s->capture) + bytes);
    if (!s->capture) {
        fprintf(stderr, "aemu-b200: capture allocation failed\n");
        return;
    }
    memcpy(s->capture->path, path, bytes);
    s->capture->number = launch;
    if (s->context.queue_entries) {
        b200_capture_abort(s, "device queue");
    }
}

static void cleanup(B200* s) {
    B200Capture* c = s->capture;
    for (unsigned i = 0; i < BUCKETS; i++) {
        Region* r = c->buckets[i];
        while (r) {
            Region* next = r->next;
            free(r->after);
            free(r);
            r = next;
        }
    }
    free(c->sorted);
    free(c);
    s->capture = NULL;
}

void b200_capture_abort(B200* s, const char* why) {
    if (s->capture) {
        fprintf(stderr, "aemu-b200: capture grid=%" PRIu64 " rejected: %s\n",
                s->capture->number, why);
        cleanup(s);
    }
}

/* A PCI translation covers a page. Standalone CUDA can have several
 * short allocations on the same page with gaps between them. */
static uint8_t* inspect(B200* s, uint64_t addr, unsigned bytes, DMAAccess access,
                        GpuMapping* mapping) {
    if (s->probe_gpu) {
        return b200_map_page(s->probe_gpu, s->opaque, addr, bytes, access, mapping);
    }
    return s->map_gpu(s->opaque, addr, bytes, access, mapping);
}

void b200_capture_access(B200* s, uint64_t addr, unsigned bytes, DMAAccess access,
                         uint8_t* p, GpuMapping* range) {
    B200Capture* c = s->capture;
    uint64_t page = addr & ~(uint64_t)(PAGE_BYTES - 1);
    if (!bytes || bytes > PAGE_BYTES - (addr - page)) {
        b200_capture_abort(s, "cross-page access");
        return;
    }
    unsigned slot = (page >> 12) & (BUCKETS - 1);
    for (Region* r = c->buckets[slot]; r; r = r->next) {
        uint64_t off = addr - r->addr;
        if (off >= r->size) {
            continue;
        }
        if (bytes > r->size - off || (uintptr_t)p != r->backing + off) {
            b200_capture_abort(s, "mapping changed");
            return;
        }
        r->access |= access;
        if (range) {
            *range = (GpuMapping){r->addr, p - off, r->size};
        }
        return;
    }

    GpuMapping span = range ? *range : (GpuMapping){0};
    if (!span.size && inspect(s, addr, bytes, access, &span) != p) {
        b200_capture_abort(s, "cannot inspect mapping");
        return;
    }
    uint64_t base = MAX(page, span.base);
    uint64_t offset = base - span.base;
    unsigned size = offset < span.size ? MIN(span.size - offset, PAGE_BYTES - (base - page)) : 0;
    if (addr < base || addr - base + bytes > size ||
        span.host + (addr - span.base) != p) {
        b200_capture_abort(s, "incomplete mapping");
        return;
    }
    if (c->count == B200_CAPTURE_MAX_REGIONS || c->bytes + size > B200_CAPTURE_MAX_BYTES) {
        b200_capture_abort(s, "snapshot limit exceeded");
        return;
    }
    Region* r = malloc(sizeof(*r) + size);
    if (!r) {
        b200_capture_abort(s, "out of memory");
        return;
    }
    uint8_t* host = span.host + offset;
    *r = (Region){.next = c->buckets[slot], .addr = base, .size = size, .access = access, .backing = (uintptr_t)host};
    memcpy(r->before, host, size);
    c->buckets[slot] = r;
    c->bytes += size;
    c->count++;
    /* The scalar and vector fast paths both consume this cached span.
     * Restrict it to the recorded page before either path may reuse it. */
    if (range) {
        *range = (GpuMapping){base, host, size};
    }
}

static int compare_backing(const void* a, const void* b) {
    const Region *x = *(Region* const*)a, *y = *(Region* const*)b;
    return (x->backing > y->backing) - (x->backing < y->backing);
}

static int compare_address(const void* a, const void* b) {
    const Region *x = *(Region* const*)a, *y = *(Region* const*)b;
    return (x->addr > y->addr) - (x->addr < y->addr);
}

void b200_capture_snapshot(B200* s) {
    B200Capture* c = s->capture;
    /* A second launch during this grid would require its interleaving
     * to be recorded too. It may already have completed or been freed. */
    if (c->number != launch) {
        b200_capture_abort(s, "overlapping grids");
        return;
    }
    if (!c->count) {
        b200_capture_abort(s, "no mapped instructions");
        return;
    }
    c->sorted = malloc(sizeof(*c->sorted) * c->count);
    if (!c->sorted) {
        b200_capture_abort(s, "out of memory");
        return;
    }
    unsigned n = 0;
    for (unsigned i = 0; i < BUCKETS; i++) {
        for (Region* r = c->buckets[i]; r; r = r->next) {
            c->sorted[n++] = r;
            if (r->access == DMA_READ && !s->probe_gpu) {
                continue;
            }
            uint8_t* p = inspect(s, r->addr, r->size, r->access, NULL);
            if (!p || (uintptr_t)p != r->backing) {
                b200_capture_abort(s, "mapping changed");
                return;
            }
            if (r->access == DMA_READ) {
                if (memcmp(p, r->before, r->size)) {
                    b200_capture_abort(s, "external input changed");
                    return;
                }
                continue;
            }
            c->bytes += r->size;
            if (c->bytes > B200_CAPTURE_MAX_BYTES) {
                b200_capture_abort(s, "snapshot limit exceeded");
                return;
            }
            r->after = malloc(r->size);
            if (!r->after) {
                b200_capture_abort(s, "out of memory");
                return;
            }
            memcpy(r->after, p, r->size);
        }
    }
    qsort(c->sorted, n, sizeof(*c->sorted), compare_backing);
    for (unsigned i = 1; i < n; i++) {
        Region* prev = c->sorted[i - 1];
        if (c->sorted[i]->backing - prev->backing < prev->size) {
            b200_capture_abort(s, "aliased pages");
            return;
        }
    }
    qsort(c->sorted, n, sizeof(*c->sorted), compare_address);
}

bool b200_capture_end(B200* s) {
    B200Capture* c = s->capture;
    if (!c) {
        return false;
    }
    const AccelCommand* cmd = &s->parent.cmd;
    if (cmd->status == AEMU_ACCEL_FAULT && b200_replayable_error(cmd->error)) {
        /* Faulting grids did not reach the pre-release snapshot. */
        b200_capture_snapshot(s);
        if (!s->capture) {
            return false;
        }
    } else if (cmd->status != AEMU_ACCEL_DONE || !c->sorted) {
        b200_capture_abort(s, cmd->error == AEMU_ACCEL_DMA_ERROR ? "DMA or replayable page fault" : "incomplete grid");
        return false;
    }
    int fd = open(c->path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        b200_capture_abort(s, strerror(errno));
        return false;
    }
    FILE* fp = fdopen(fd, "wb");
    bool ok = fp && b200_capture_write_header(fp, s, c->count);
    for (unsigned i = 0; ok && i < c->count; i++) {
        Region* r = c->sorted[i];
        ok = b200_capture_write_page(fp, r->addr, r->size, r->access, r->before, r->after);
    }
    if (!fp) {
        close(fd);
    } else if (fclose(fp)) {
        ok = false;
    }
    if (!ok) {
        unlink(c->path);
        b200_capture_abort(s, "write failed");
        return false;
    }
    fprintf(stderr, "aemu-b200: captured grid=%" PRIu64 " regions=%u bytes=%zu file=%s\n",
            c->number, c->count, c->bytes, c->path);
    cleanup(s);
    return true;
}
