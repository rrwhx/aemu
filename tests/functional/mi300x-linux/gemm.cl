/* One wave computes one row. Avoid device library calls so the code
 * object can be built with a distribution's LLVM toolchain alone. */
kernel void gemm(global float *out, global const float *a,
                 global const float *b, unsigned k)
{
    unsigned row = __builtin_amdgcn_workgroup_id_x();
    unsigned col = __builtin_amdgcn_workitem_id_x();
    float sum = 0;
    for (unsigned i = 0; i < k; ++i) {
        sum += a[row * k + i] * b[i * 64 + col];
    }
    out[row * 64 + col] = sum;
}

/* One CDNA matrix instruction computes a 16x16 tile at K=4. Each lane
 * supplies A[row,k] and B[k,col] and receives four consecutive rows. */
kernel void mfma(global float *out, global const float *a, global const float *b)
{
    unsigned lane = __builtin_amdgcn_workitem_id_x();
    unsigned col = lane % 16, k = lane / 16;
    float4 tile = __builtin_amdgcn_mfma_f32_16x16x4f32(
        a[col * 4 + k], b[k * 16 + col], (float4)0, 0, 0, 0);
    for (unsigned i = 0; i < 4; i++) {
        out[(4 * k + i) * 16 + col] = tile[i];
    }
}
