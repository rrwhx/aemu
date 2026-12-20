/* HIP's gfx942 device table and Composable Kernel's float8.hpp specify
 * FNUZ on MI300. The OCP table in ISA section 7.2 uses different biases
 * and special values. Here 0x80 is the only NaN and zero is unsigned.
 * Keep these semantics local to the GPU's VALU and matrix core.
 */
static uint32_t fnuz_decode(uint8_t value, bool bf8)
{
    if (!(value & 127)) {
        return value ? 0x7fc00000 : 0;
    }

    unsigned frac = bf8 ? 2 : 3;
    int bias = bf8 ? 16 : 8;
    int exp = (value & 127) >> frac;
    unsigned mant = value & ((1u << frac) - 1);

    if (!exp) {
        /* Every nonzero subnormal is representable as a normal F32. */
        unsigned shift = frac + clz32(mant) - 31;
        mant = (mant << shift) - (1u << frac);
        exp = 1 - (int)shift;
    }
    return ((uint32_t)(value & 128) << 24) | ((127 + exp - bias) << 23) |
           (mant << (23 - frac));
}

static uint8_t fnuz_encode(uint32_t word, bool bf8, bool saturate,
                           bool stochastic, uint32_t random)
{
    uint32_t sign = (word >> 24) & 128;
    uint32_t abs = float32_abs(word);
    uint32_t max = bf8 ? 0x47600000 : 0x43700000; /* 57344 or 240 */
    if (abs > max) {
        return saturate && abs <= float32_infinity ? sign | 127 : 128;
    }

    unsigned frac = bf8 ? 2 : 3;
    int exp = (int)(abs >> 23) - 127 + (bf8 ? 16 : 8);
    unsigned shift = 23 - frac;
    uint32_t mant = 0x800000 | (abs & 0x7fffff);
    if (exp < 1) {
        /* Subnormal: keep the implicit one and round just once. */
        shift += 1 - exp;
        exp = 1;
    }
    if (shift > 24 && !stochastic) {
        return 0;
    }
    if (stochastic) {
        /* CVT_SR consumes the top 20 (FP8) or 21 (BF8) random bits. */
        unsigned drop = 23 - frac;
        mant = (shift - drop >= 24 ? 0 : mant >> (shift - drop)) +
               (random >> (32 - drop));
        shift = drop;
    } else {
        /* Round to nearest with ties to even. A carry naturally advances
         * the exponent, including at the normal/subnormal boundary. */
        mant += (1u << (shift - 1)) - 1 + ((mant >> shift) & 1);
    }
    uint32_t packed = ((exp - 1) << frac) + (mant >> shift);
    return packed ? sign | packed : 0;
}
