#include "mi300x-kernels.h"

static void test_mi300x(void) {
    static uint32_t a[64], b[64], d[64][4], exchange[128];
    static uint64_t args[4] __attribute__((aligned(16)));
    static uint64_t signal[8] __attribute__((aligned(64))) = {1, 2};
    static uint64_t kd[2][8] __attribute__((aligned(64)));
    static uint64_t packet[2][8] __attribute__((aligned(64)));

    for (unsigned i = 0; i < 2; i++) {
        unsigned items = i ? 128 : 64;
        unsigned lds = i ? sizeof(exchange) : 0;
        uintptr_t code = (uintptr_t)(i ? mi_exchange : mi_kernel);
        kd[i][0] = lds;
        kd[i][1] = i ? 8 : 24;
        kd[i][2] = (uint64_t)code - (uintptr_t)kd[i];
        kd[i][5] = UINT64_C(1) << 32;      /* accum_offset = 8 */
        kd[i][6] = UINT64_C(0x8400af0040); /* two user SGPRs, group ID X */
        kd[i][7] = 8;                      /* kernarg_segment_ptr */
        packet[i][0] = UINT64_C(0x0001000000010002) | ((uint64_t)items << 32);
        packet[i][1] = ((uint64_t)items << 32) | 1;
        packet[i][2] = UINT64_C(0x100000001);
        packet[i][3] = (uint64_t)lds << 32;
        packet[i][4] = (uintptr_t)kd[i];
        packet[i][5] = (uintptr_t)&args[i * 3];
        packet[i][7] = (uintptr_t)signal;
    }

    for (unsigned lane = 0; lane < 64; lane++) {
        /* A[i,k] = 2^(i % 2), B[k,j] = 2^(j & 2) * [1,1,2,4][k]. */
        unsigned k = lane / 16;
        a[lane] = (127 + (lane & 1)) << 23;
        b[lane] = (127 + (lane & 2) + (k ? k - 1 : 0)) << 23;
    }
    args[0] = (uintptr_t)a;
    args[1] = (uintptr_t)b;
    args[2] = (uintptr_t)d;
    args[3] = (uintptr_t)exchange;
    submit(MI300X, packet, 2);
    for (unsigned i = 0; i < 128; i++) {
        unsigned source = i ^ 64;
        CHECK(exchange[i] == source + (source < 32 ? 7 : 0));
    }
    CHECK(!signal[1]);
    for (unsigned lane = 0; lane < 64; lane++) {
        for (unsigned i = 0; i < 4; i++) {
            CHECK(d[lane][i] == (130 + (i & 1) + (lane & 2)) << 23);
        }
    }

    kd[0][2] = (uint64_t)(uintptr_t)mi_fp8 - (uintptr_t)kd[0];
    signal[1] = 1;
    submit(MI300X, packet, 1);
    CHECK(!signal[1]);
    for (unsigned lane = 0; lane < 64; lane++) {
        CHECK(d[lane][0] == 0x42000000); /* 32.0 */
        CHECK(d[lane][1] == 0x3f800000 && d[lane][2] == 0x3f800000);
        CHECK(d[lane][3] == 0xc440c840);
    }

    /* Reject unknown machine code, and let the guest bound a kernel
     * that never reaches S_ENDPGM. Neither fault may signal completion. */
    static _Alignas(256) uint32_t control[2];
    signal[1] = 1;
    kd[0][2] = (uint64_t)(uintptr_t)control - (uintptr_t)kd[0];
    control[0] = UINT32_MAX;
    start(MI300X, (uintptr_t)packet, 1);
    finish(MI300X, AEMU_ACCEL_BAD_INSN);
    CHECK(read32(MI300X, AEMU_ACCEL_DETAIL) == control[0]);
    CHECK(read32(MI300X, AEMU_MI_PC_LO) == (uint32_t)(uintptr_t)control);
    CHECK(signal[1] == 1);

    control[0] = 0xbf82ffff; /* s_branch -1 */
    write32(MI300X, AEMU_MI_LIMIT, 129);
    start(MI300X, (uintptr_t)packet, 1);
    finish(MI300X, AEMU_ACCEL_LIMIT);
    CHECK(read32(MI300X, AEMU_ACCEL_STEPS_LO) == 129);
    CHECK(signal[1] == 1);

    control[0] = 0xbf810000; /* s_endpgm */
    submit(MI300X, packet, 1);
    CHECK(read32(MI300X, AEMU_ACCEL_STEPS_LO) == 1);
    CHECK(!signal[1]);
    write32(MI300X, AEMU_ACCEL_CMD, AEMU_ACCEL_RESET);
    CHECK(read32(MI300X, AEMU_MI_LIMIT) == AEMU_MI_DEFAULT_LIMIT);
}
