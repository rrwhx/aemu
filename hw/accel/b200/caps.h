#ifndef AEMU_SM100_CAPS_H
#define AEMU_SM100_CAPS_H

/* The topology exposed to RM and the host CUDA adapter must admit a
 * full cluster on one GPC. The execution model is still single-threaded. */
enum {
    GB100_GPCS = 1,
    TPCS_PER_GPC = 4,
    SMS_PER_TPC = 2,
    GB100_TPCS = GB100_GPCS * TPCS_PER_GPC,
    GB100_SMS = GB100_TPCS * SMS_PER_TPC,
    LANES = 32,
    THREADS_PER_SM = 2048,
    SM100_RESERVED_SHARED = 1024,
    MAX_WARPS = 32,
    MAX_CLUSTER_CTAS = 8,
    CTAS_PER_SM = 2,
    MAX_CTAS = CTAS_PER_SM * GB100_SMS,
};

_Static_assert(TPCS_PER_GPC* SMS_PER_TPC >= MAX_CLUSTER_CTAS, "cluster must fit on one GPC");
#endif
