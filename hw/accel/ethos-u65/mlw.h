#ifndef AEMU_ETHOS_U65_MLW_H
#define AEMU_ETHOS_U65_MLW_H

/* State for one compressed weight stream. The caller supplies zero-filled
 * RAM sized for the exact number of weights, including ublock padding. */
typedef struct MlwDecoder {
    size_t bit, used;
    unsigned direct, entries, width;
    uint16_t palette[32];
    bool defined, alternating, truncated, compressed;
    unsigned weight_bits, zero_bits;
    unsigned nw, nz;
    unsigned wq, zq, wi, zi, wr, zr;
    uint16_t weights[32768];
    uint32_t runs[32769];
} MlwDecoder;

typedef enum MlwResult {
    MLW_ERROR,
    MLW_MORE,
    MLW_DONE,
} MlwResult;

MlwResult u65_mlw_decode(MlwDecoder* d, const uint8_t* stream, size_t bytes,
                         int16_t* out, size_t count);

#endif
