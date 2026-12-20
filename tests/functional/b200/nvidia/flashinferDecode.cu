/* FlashInfer batched GQA decode with non-contiguous KV pages. */
#include "computeCheck.cuh"
#include <array>
#include <flashinfer/attention/default_decode_params.cuh>
#include <flashinfer/attention/variants.cuh>
#include <flashinfer/attention/decode.cuh>

constexpr int batch = 2, dim = 128, heads = 2, groups = 4, page = 16;
using Lengths = std::array<int, batch>;

static void append(flashinfer::paged_kv_t<half, int> cache, const Lengths& lengths, int step,
                   const DeviceArray<int>& ids, const DeviceArray<int>& offsets,
                   DeviceArray<half>& k, DeviceArray<half>& v) {
    // Scatter the initial ragged prompts. Subsequent launches append
    // exactly one token per request, even after recycling a page.
    constexpr int stride = heads * dim;
    int n = step ? batch : lengths[0] + lengths[1];
    DeviceArray<int> slots(n), pos(n);
    DeviceArray<half> keys(n * stride), values(n * stride);
    keys.fill(100 + step);
    values.fill(200 + step);
    int row = 0;
    for (int b = 0; b < batch; ++b) {
        for (int j = step ? lengths[b] - 1 : 0; j < lengths[b]; ++j) {
            slots.host[row] = b;
            pos.host[row] = j;
            int id = ids.host[offsets.host[b] + j / page];
            int dest = (id * page + j % page) * stride;
            std::copy_n(keys.host.data() + row * stride, stride, k.host.data() + dest);
            std::copy_n(values.host.data() + row * stride, stride, v.host.data() + dest);
            ++row;
        }
    }
    if (step) {
        CUDA_CHECK(flashinfer::AppendPagedKVCacheDecode(cache, keys.ptr, values.ptr));
    } else {
        slots.upload();
        pos.upload();
        CUDA_CHECK(flashinfer::AppendPagedKVCache(cache, keys.ptr, values.ptr, slots.ptr, pos.ptr,
                                                  n, stride, dim, stride, dim));
    }
    std::vector<half> actual(k.host.size());
    for (auto* buffer : {&k, &v}) {
        CUDA_CHECK(cudaMemcpy(actual.data(), buffer->ptr, buffer->bytes(), cudaMemcpyDeviceToHost));
        if (std::memcmp(actual.data(), buffer->host.data(), buffer->bytes())) {
            std::fprintf(stderr, "Paged KV append mismatch at step %d\n", step);
            std::exit(1);
        }
    }
}

static void decode(std::initializer_list<Lengths> plan, int chunk_size) {
    using namespace flashinfer;
    constexpr int queries = heads * groups;
    auto units = [](int n, int size) {
        return (n + size - 1) / size;
    };
    Lengths maximum{};
    for (auto lengths : plan) {
        for (int b = 0; b < batch; ++b) {
            maximum[b] = std::max(maximum[b], lengths[b]);
        }
    }
    int base[] = {0, units(maximum[0], page)};
    int pages = base[1] + units(maximum[1], page);
    int parts = units(maximum[0], chunk_size) + units(maximum[1], chunk_size);
    DeviceArray<half> q(batch * queries * dim), out(batch * queries * dim);
    DeviceArray<half> k(pages * page * heads * dim), v(pages * page * heads * dim);
    DeviceArray<float> lse(batch * queries);
    DeviceArray<int> ids(pages), offsets(batch + 1), last(batch);
    DeviceArray<int> requests(parts), tiles(parts), merge(batch + 1), chunk(1);
    DeviceArray<half> partial(parts * queries * dim);
    DeviceArray<float> scores(parts * queries);
    k.fill(10);
    v.fill(11);
    paged_kv_t<half, int> cache(heads, page, dim, batch, QKVLayout::kNHD, k.ptr, v.ptr,
                                ids.ptr, offsets.ptr, last.ptr);
    float scale = 1.0f / std::sqrt(float(dim));
    BatchDecodeParams<half, half, half, int> params(
        q.ptr, nullptr, cache, out.ptr, lse.ptr, nullptr, queries, dim * queries, dim,
        -1, 0, scale, 1, 10000);
    params.o_indptr = merge.ptr;
    params.request_indices = requests.ptr;
    params.kv_tile_indices = tiles.ptr;
    params.kv_chunk_size_ptr = chunk.ptr;
    using Variant = DefaultAttention<false, false, false, false>;
    int step = 0;
    for (auto lengths : plan) {
        q.fill(9 + step);
        // Each request has a stable set of non-contiguous physical pages.
        int index = 0;
        for (int b = 0; b < batch; b++) {
            for (int j = 0; j < units(lengths[b], page); j++) {
                int id = base[b] + j;
                ids.host[index++] = id % 2 ? id / 2 : pages - 1 - id / 2;
            }
            offsets.host[b + 1] = index;
            last.host[b] = (lengths[b] - 1) % page + 1;
        }
        for (auto* a : {&ids, &offsets, &last}) {
            a->upload();
        }
        append(cache, lengths, step++, ids, offsets, k, v);
        for (bool split : {false, true}) {
            chunk.host[0] = split ? chunk_size : pages * page;
            int count = 0;
            for (int b = 0; b < batch; b++) {
                for (int j = 0; j < units(lengths[b], chunk.host[0]); j++) {
                    requests.host[count] = b;
                    tiles.host[count++] = j;
                }
                merge.host[b + 1] = count;
            }
            params.padded_batch_size = count;
            for (auto* a : {&requests, &tiles, &merge, &chunk}) {
                a->upload();
            }
            out.poison();
            lse.poison();
            CUDA_CHECK((BatchDecodeWithPagedKVCacheDispatched<dim, PosEncodingMode::kNone, Variant>(
                params, split ? partial.ptr : nullptr, split ? scores.ptr : nullptr, nullptr)));
            CUDA_CHECK(cudaDeviceSynchronize());
            out.download();
            lse.download();
            Comparison diff{0.001}, logsum{0.001};
            for (int b = 0; b < batch; b++) {
                int length = lengths[b];
                for (int h = 0; h < queries; h++) {
                    int i = b * queries + h;
                    double expected = check_attention(
                        diff, q.host.data() + i * dim, out.host.data() + i * dim, length, dim, dim,
                        scale, [&](int j) {
                            int id = ids.host[offsets.host[b] + j / page];
                            int pos = ((id * page + j % page) * heads + h / groups) * dim;
                            return std::make_pair(k.host.data() + pos, v.host.data() + pos);
                        });
                    logsum.check(lse.host[i] * std::log(2.0), expected);
                }
            }
            std::printf("FlashInfer %s decode passed elements=%d max_error=%g lse_error=%g\n",
                        split ? "split" : "paged", diff.count, diff.maximum, logsum.maximum);
        }
    }
}

int main() {
    decode({{37, 89}}, 32);
    decode({{511, 1007}, {512, 1008}, {513, 1009}}, 128);
    std::puts("FlashInfer page boundary passed steps=3");
    // Request 0 crosses a split boundary while request 1 replaces
    // its prompt. The rest of its old pages must stay untouched.
    decode({{2047, 31}, {2048, 32}, {2049, 1}, {2050, 2}}, 256);
    std::puts("FlashInfer paged append and reuse passed steps=4");
}
