#include "exec-loop.h"

#if defined(CONFIG_STAT) && !defined(CONFIG_DIFF)
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static struct timespec stats_started;
static const uint64_t* stats_icount;
static uint64_t stats_initial_count;
static const DecodeStats* stats_decode;
static DecodeStats stats_initial_decode;

void exec_stats_finish(void) {
    const uint64_t* icount = stats_icount;
    stats_icount = NULL;
    struct timespec now;
    if (!icount || clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return;
    }
    double seconds =
        (now.tv_sec - stats_started.tv_sec) + (now.tv_nsec - stats_started.tv_nsec) * 1e-9;
    uint64_t count = *icount - stats_initial_count;
    fprintf(stderr,
            "aemu-stat: instructions=%" PRIu64 " host_seconds=%.6f instructions_per_second=%.0f\n",
            count, seconds, seconds > 0 ? count / seconds : 0.0);
    fprintf(stderr, "aemu-decode: hits=%" PRIu64 " fills=%" PRIu64 " fallback=%" PRIu64 "\n",
            stats_decode->hits - stats_initial_decode.hits,
            stats_decode->fills - stats_initial_decode.fills,
            stats_decode->fallback - stats_initial_decode.fallback);
}

void exec_stats_start(const uint64_t* icount, const DecodeStats* decode) {
    if (clock_gettime(CLOCK_MONOTONIC, &stats_started) == 0) {
        stats_icount = icount;
        stats_initial_count = *icount;
        stats_decode = decode;
        stats_initial_decode = *decode;
        /* Preserve statistics on fatal host-side errors. */
        atexit(exec_stats_finish);
    }
}
#endif
