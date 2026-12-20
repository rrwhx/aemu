#ifndef AEMU_B200_CAPTURE_H
#define AEMU_B200_CAPTURE_H

#include "internal.h"

enum {
    B200_CAPTURE_MAX_BYTES = 512 << 20, /* initial and final memory combined */
    B200_CAPTURE_MAX_REGIONS = 1 << 20,
};

void b200_capture_begin(B200* s);
void b200_capture_abort(B200* s, const char* why);
void b200_capture_snapshot(B200* s);
bool b200_capture_end(B200* s);
void b200_capture_access(B200* s, uint64_t addr, unsigned bytes, DMAAccess access,
                         uint8_t* p, GpuMapping* range);

bool b200_capture_write_header(FILE* fp, const B200* s, uint32_t count);
bool b200_capture_write_page(FILE* fp, uint64_t addr, uint32_t size, DMAAccess access,
                             const uint8_t* before, const uint8_t* after);
bool b200_replay_start(B200* s);

typedef struct B200Outcome {
    uint64_t steps, pc, lo, hi, fault;
    uint32_t status, error, detail, warp;
} B200Outcome;

/* Only failures within the SM are reproducible without the submitting
 * process, its DMA mappings and a guest fault handler. */
static inline bool b200_replayable_error(unsigned error) {
    return error == AEMU_ACCEL_BAD_INSN || error == AEMU_ACCEL_UNSUPPORTED ||
           error == AEMU_ACCEL_DEVICE_ERROR || error == AEMU_ACCEL_LIMIT;
}

B200Outcome b200_outcome(const B200* s);
bool b200_read_snapshot(FILE* fp, B200* s, B200Outcome* expected, uint32_t* count);
bool b200_read_region(FILE* fp, uint64_t* addr, uint32_t* size, DMAAccess* access);

#endif
