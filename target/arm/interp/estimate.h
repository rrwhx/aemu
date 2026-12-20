#ifndef AEMU_ARM_INTERP_ESTIMATE_H
#define AEMU_ARM_INTERP_ESTIMATE_H

#include "fpu/softfloat.h"

uint32_t aarch64_recpe_f16(uint32_t input, float_status* fpst);
uint32_t aarch64_rsqrte_f16(uint32_t input, float_status* fpst);
float32 aarch64_recpe_f32(float32 input, float_status* fpst);
float64 aarch64_recpe_f64(float64 input, float_status* fpst);
float32 aarch64_rsqrte_f32(float32 input, float_status* fpst);
float64 aarch64_rsqrte_f64(float64 input, float_status* fpst);
uint32_t aarch64_recpe_u32(uint32_t a);
uint32_t aarch64_rsqrte_u32(uint32_t a);

#endif
