#ifndef AEMU_EXEC_DECODE_STATS_H
#define AEMU_EXEC_DECODE_STATS_H

#include <stdbool.h>
#include <stdint.h>

typedef struct DecodeStats {
    uint64_t hits, fills, fallback;
} DecodeStats;

static inline void decode_stats_hit(DecodeStats* stats) {
    stats->hits++;
}

static inline void decode_stats_slow(DecodeStats* stats, bool filled) {
    if (filled) {
        stats->fills++;
    } else {
        stats->fallback++;
    }
}

#endif
