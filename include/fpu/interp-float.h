/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef AEMU_FPU_INTERP_FLOAT_H
#define AEMU_FPU_INTERP_FLOAT_H

#include "fpu/softfloat.h"

enum { FLOAT8_E5M2,
       FLOAT8_E4M3 };
float16 float8_to_float16(uint8_t a, unsigned format, int scale, float_status* s);
float32 float8_to_float32(uint8_t a, unsigned format, float_status* s);
bfloat16 float8_to_bfloat16(uint8_t a, unsigned format, int scale, float_status* s);
uint8_t float16_to_float8(float16 a, unsigned format, int scale, bool saturate,
                          float_status* s);
uint8_t bfloat16_to_float8(bfloat16 a, unsigned format, int scale, bool saturate,
                           float_status* s);
uint8_t float32_to_float8(float32 a, unsigned format, int scale, bool saturate,
                          float_status* s);
uint32_t float8_dotadd(uint64_t a, uint64_t b, unsigned count,
                       unsigned format_a, unsigned format_b, int scale,
                       uint32_t acc, bool half, float_status* s);

float32 bfloat16_dot2(uint32_t a, uint32_t b, float_status* s);
float32 float16_dot2(uint32_t a, uint32_t b, float_status* s);
float32 float32_round_to_int_scaled(float32 a, unsigned scale, float_status* s);
float64 float64_round_to_int_scaled(float64 a, unsigned scale, float_status* s);

#endif
