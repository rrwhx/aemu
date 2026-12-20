/* Ethos-U65 TRM 102023_0000_06, section 4.7. The two Golomb-Rice
 * streams share a chunk, with remainders one chunk behind quotients. */
#include "qemu/osdep.h"
#include "mlw.h"

typedef struct BitReader {
    const uint8_t* data;
    size_t pos, end;
    bool error;
} BitReader;

/* All fields are LSB first, at most 15 bits. */
static unsigned take(BitReader* r, unsigned n) {
    unsigned value = 0;
    if (n > r->end - r->pos) {
        r->error = true;
        return 0;
    }
    for (unsigned i = 0; i < n;) {
        unsigned bit = r->pos & 7;
        unsigned used = MIN(n - i, 8 - bit);
        value |= ((r->data[r->pos / 8] >> bit) & ((1u << used) - 1)) << i;
        r->pos += used;
        i += used;
    }
    return value;
}

static bool header(MlwDecoder* d, BitReader* r) {
    unsigned zdiv = take(r, 3);
    if (zdiv == 7) {
        unsigned pad = -r->pos & 7;
        d->defined = false;
        return take(r, pad) == (1u << pad) - 1;
    }
    if (zdiv == 4 || zdiv == 5) {
        return false;
    }
    d->nw = take(r, 15) + 1;
    unsigned wdiv = take(r, 3);
    d->truncated = take(r, 1);
    bool new_palette = take(r, 1);
    if (wdiv == 6 || (!new_palette && (!d->defined || d->alternating != (zdiv < 4)))) {
        return false;
    }
    if (new_palette) {
        d->defined = true;
        d->direct = take(r, 5);
        d->entries = take(r, 5);
        d->entries += d->entries != 0;
        d->width = take(r, 3) + 2;
        for (unsigned i = 0; i < d->entries; i++) {
            d->palette[i] = take(r, d->width);
        }
    }
    d->alternating = zdiv < 4;
    d->nz = d->alternating ? d->nw + new_palette : 0;
    d->zero_bits = zdiv;
    d->weight_bits = wdiv;
    d->compressed = wdiv != 7;
    if (wdiv == 7) {
        /* Uncompressed chunks contain only remainders. */
        d->weight_bits = d->entries ? 32u - __builtin_clz(d->entries - 1) : d->width;
    }
    d->wq = d->zq = d->wi = d->zi = d->wr = d->zr = 0;
    return true;
}

static bool chunk(MlwDecoder* d, BitReader* r) {
    unsigned wi = d->wi, zi = d->zi;
    bool weights = wi < d->nw && (!d->alternating || wi < zi + 8);
    bool zeros = zi < d->nz && wi >= zi;
    unsigned first = weights && d->compressed ? take(r, 12) : 0;
    if (zeros) {
        unsigned n = d->zero_bits < 3 ? 12 : 8;
        unsigned unary = take(r, n);
        for (unsigned i = 0; i < n && d->zi < d->nz; i++) {
            if (unary & (1u << i)) {
                d->zq++;
            } else {
                d->runs[d->zi++] = d->zq << d->zero_bits;
                d->zq = 0;
            }
        }
    }
    if (weights) {
        unsigned second = take(r, __builtin_popcount(first));
        unsigned n = d->weight_bits > 5 ? 8 : 12;
        for (unsigned i = 0; i < n && d->wi < d->nw; i++) {
            unsigned code = 0;
            if (first & (1u << i)) {
                code = 1 + (second & 1);
                second >>= 1;
            }
            d->wq += code;
            if (d->wq >= 32) {
                return false;
            }
            if (code != 2 || d->truncated) {
                d->weights[d->wi++] = d->wq << d->weight_bits;
                d->wq = 0;
            }
        }
    }
    while (d->wr < wi) {
        d->weights[d->wr++] |= take(r, d->weight_bits);
    }
    while (d->zr < zi) {
        d->runs[d->zr++] |= take(r, d->zero_bits);
    }
    return true;
}

static bool expand(MlwDecoder* d, int16_t* out, size_t count) {
    size_t pos = d->used;
    if (d->nz > d->nw) {
        pos += d->runs[0];
    }
    for (unsigned i = 0; i < d->nw; i++) {
        unsigned index = d->weights[i];
        unsigned raw = index < d->entries ? d->palette[index] : index - d->entries + d->direct;
        if (index >= 512 || raw >= 512 || pos >= count) {
            return false;
        }
        int magnitude = raw >> 1;
        if (magnitude) {
            out[pos] = (raw & 1) ? -magnitude : magnitude;
        }
        pos++;
        if (d->alternating) {
            pos += d->runs[i + (d->nz > d->nw)];
        }
    }
    d->used = pos;
    d->nw = 0;
    return pos <= count;
}

MlwResult u65_mlw_decode(MlwDecoder* d, const uint8_t* stream, size_t bytes,
                         int16_t* out, size_t count) {
    BitReader r = {stream, d->bit, bytes * 8, false};
    for (unsigned budget = 0; budget < 4096; budget++) {
        if (!d->nw) {
            if (r.pos == r.end) {
                return d->used == count ? MLW_DONE : MLW_ERROR;
            }
            if (!header(d, &r) || r.error || d->nw > count - d->used) {
                return MLW_ERROR;
            }
        } else {
            if (!chunk(d, &r) || r.error) {
                return MLW_ERROR;
            }
            if (d->wr == d->nw && d->zr == d->nz) {
                if (!expand(d, out, count)) {
                    return MLW_ERROR;
                }
                break;
            }
        }
    }
    d->bit = r.pos;
    return MLW_MORE;
}
