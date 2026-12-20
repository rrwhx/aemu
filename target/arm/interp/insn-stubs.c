#include "qemu/osdep.h"
#include "insns.h"

/* Encodings for features outside the modeled Armv8.0-A CPU. An overlap
 * group can still select and cache its architectural fallback (for example, HINT). */
#define UNSUPPORTED(name)                                 \
    bool trans_##name(DisasContext* ctx, arg_##name* p) { \
        (void)ctx;                                        \
        (void)p;                                          \
        return false;                                     \
    }

/* Hints with an architectural NOP fallback */
UNSUPPORTED(ESB)
#ifndef CONFIG_USER_ONLY
UNSUPPORTED(GCSB)
UNSUPPORTED(CHKFEAT)
UNSUPPORTED(GCSSTR)
#endif

/* System instructions */
UNSUPPORTED(MSR_i_ALLINT)
UNSUPPORTED(HLT)

/* Load/store and atomic extensions */
UNSUPPORTED(STZGM)
UNSUPPORTED(STGM)
UNSUPPORTED(LDGM)
UNSUPPORTED(SETGP)
UNSUPPORTED(SETGM)
UNSUPPORTED(SETGE)

#undef UNSUPPORTED
