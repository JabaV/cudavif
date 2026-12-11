#include "restoration_gpu.cuh"

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace av1g {
namespace {

constexpr int width = 32, height = 4, threads = width * height;
constexpr int box_width = width + 2, box_height = height + 2;
constexpr int input_width = width + 6, input_height = height + 6;
constexpr int sets = 16, choices = 6, scores_per_unit = sets * choices + 1;

struct GuidedTile {
    uint16_t pixels[input_height][input_width];
    uint32_t coefficients[2][box_height][box_width];
};

template<int Radius>
__device__ int variance_scale(int set) {
    // Rounded reciprocal of n*n*epsilon in Q20, AV1 section 7.17.3.
    constexpr int wide[sets] = {140, 112, 93, 80, 70, 58, 47, 37, 30, 25, 0, 0, 0, 0, 56, 22};
    constexpr int narrow[sets] = {3236, 2158, 1618, 1438, 1295, 1177, 1079, 996,
                                  925, 863, 2589, 1618, 1177, 925, 0, 0};
    return Radius == 2 ? wide[set] : narrow[set];
}

template<int Depth, int Radius>
__device__ void derive_ab(GuidedTile &tile, int scale, bool odd_start) {
    constexpr int n = (2 * Radius + 1) * (2 * Radius + 1);
    constexpr int reciprocal = (4096 + n / 2) / n;
    constexpr int pass = Radius == 2 ? 0 : 1;
    for (int i = threadIdx.x; i < box_height * box_width; i += threads) {
        const int y = i / box_width, x = i % box_width;
        if (Radius == 2 && ((y + int(odd_start)) & 1))
            continue; // only odd box centers relative to the stripe are used for radius 2
        int sum = 0, squares = 0;
#pragma unroll
        for (int dy = -Radius; dy <= Radius; ++dy)
#pragma unroll
            for (int dx = -Radius; dx <= Radius; ++dx) {
                const int value = tile.pixels[y + 2 + dy][x + 2 + dx];
                sum += value;
                squares += value * value;
            }
        const int mean = (sum + ((1 << (Depth - 8)) >> 1)) >> (Depth - 8);
        const int normalized = (squares + ((1 << (2 * (Depth - 8))) >> 1)) >> (2 * (Depth - 8));
        const uint32_t variance = max(0, normalized * n - mean * mean);
        const unsigned z = (uint64_t(variance) * scale + (1u << 19)) >> 20;
        const unsigned a = z >= 255 ? 256 : z == 0 ? 1 : ((z << 8) + z / 2) / (z + 1);
        const unsigned b = ((256 - a) * unsigned(sum) * reciprocal + 2048) >> 12;
        tile.coefficients[pass][y][x] = a | (b << 9);
    }
}

template<int Radius>
__device__ int guided_residual(const GuidedTile &tile, int x, int y, int center, bool odd_start) {
    constexpr int pass = Radius == 2 ? 0 : 1;
    unsigned a = 0, b = 0;
#pragma unroll
    for (int dy = 0; dy < 3; ++dy) {
        if (Radius == 2 && ((y + dy + int(odd_start)) & 1))
            continue;
#pragma unroll
        for (int dx = 0; dx < 3; ++dx) {
            const unsigned c = tile.coefficients[pass][y + dy][x + dx];
            const int weight = Radius == 2 ? (dx == 1 ? 6 : 5) : (dx == 1 || dy == 1 ? 4 : 3);
            a += weight * (c & 511u);
            b += weight * (c >> 9);
        }
    }
    const int shift = Radius == 2 && ((y + int(odd_start)) & 1) ? 8 : 9;
    return int((a * center + b + (1u << (shift - 1))) >> shift) - center * 16;
}

__device__ SgrUnit candidate(SgrUnit base, int index) {
    const bool wide = sgr_uses_radius2(base.set), narrow = sgr_uses_radius1(base.set);
    int x0 = wide ? base.weight[0] : 0;
    int x1 = narrow ? base.weight[1] : 95;
    switch (index) {
    case 1: if (wide) x0 -= 6; break;
    case 2: if (wide) x0 += 6; break;
    case 3: if (narrow) x1 -= 6; break;
    case 4: if (narrow) x1 += 6; break;
    case 5:
        if (wide) x0 = (3 * x0) / 4;
        if (narrow) x1 = 128 - x0 - (3 * (128 - base.weight[0] - x1)) / 4;
        break;
    }
    base.weight[0] = min(31, max(-96, x0));
    base.weight[1] = min(95, max(-32, x1));
    return base;
}

template<int Depth>
__device__ int projected(int center, int f0, int f1, const SgrUnit &u) {
    const int w0 = sgr_uses_radius2(u.set) ? u.weight[0] : 0;
    const int w1 = sgr_uses_radius1(u.set) ? 128 - w0 - u.weight[1] : 0;
    const int delta = (w0 * f0 + w1 * f1 + 1024) >> 11;
    return min((1 << Depth) - 1, max(0, center + delta));
}

enum class Pass { fit, measure, apply };

template<class T>
__device__ T block_sum(T v, T *warp_totals) {
    for (int step = 16; step; step >>= 1)
        v += __shfl_down_sync(0xffffffffu, v, step);
    if ((threadIdx.x & 31) == 0)
        warp_totals[threadIdx.x >> 5] = v;
    __syncthreads();
    const T sum = warp_totals[0] + warp_totals[1] + warp_totals[2] + warp_totals[3];
    __syncthreads();
    return sum;
}

template<int Depth, class Sample, Pass pass>
__global__ void sgr_units(RestorationPlane p, SgrUnit *fits, uint64_t *scores, const SgrUnit *selected,
                          Sample *output, int output_stride) {
    __shared__ GuidedTile tile;
    __shared__ long long warp_totals[threads / 32];
    constexpr bool apply = pass == Pass::apply;
    const int index = blockIdx.x;
    const auto unit = unit_bounds(p, index);
    const int set = apply ? selected[index].set : blockIdx.y;
    SgrUnit fit;
    if constexpr (apply)
        fit = selected[index];
    if constexpr (pass == Pass::measure)
        fit = fits[index * sets + set];
    const int scale0 = !apply || fit.enabled ? variance_scale<2>(set) : 0;
    const int scale1 = !apply || fit.enabled ? variance_scale<1>(set) : 0;
    SgrUnit proposals[choices];
    if constexpr (pass == Pass::measure)
        for (int k = 0; k < choices; ++k)
            proposals[k] = candidate(fit, k);

    long long accum[choices + 1]{};
    const auto *original = static_cast<const Sample *>(p.original);
    const auto *cdef = static_cast<const Sample *>(p.cdef);
    const int local_x = threadIdx.x % width, local_y = threadIdx.x / width;
    for (int top = unit.y0; top < unit.y1;) {
        const auto band = band_bounds(p, top);
        const int end = min(unit.y1, band.y1);
        for (int by = top; by < end; by += height)
            for (int bx = unit.x0; bx < unit.x1; bx += width) {
                const bool odd = (by - band.y0) & 1;
                if (scale0 || scale1) {
                    for (int i = threadIdx.x; i < input_width * input_height; i += threads) {
                        const int x = i % input_width, y = i / input_width;
                        tile.pixels[y][x] = reference_sample<Sample>(p, band, bx + x - 3, by + y - 3);
                    }
                    __syncthreads();
                    if (scale0) derive_ab<Depth, 2>(tile, scale0, odd);
                    if (scale1) derive_ab<Depth, 1>(tile, scale1, odd);
                    __syncthreads();
                }
                const int x = bx + local_x, y = by + local_y;
                if (x < unit.x1 && y < end) {
                    const int center = cdef[size_t(y) * p.cdef_stride + x];
                    const int f0 = scale0 ? guided_residual<2>(tile, local_x, local_y, center, odd) : 0;
                    const int f1 = scale1 ? guided_residual<1>(tile, local_x, local_y, center, odd) : 0;
                    if constexpr (apply) {
                        output[size_t(y) * output_stride + x] = fit.enabled ? projected<Depth>(center, f0, f1, fit) : center;
                    } else {
                        const int target = original[size_t(y) * p.original_stride + x] - center;
                        if constexpr (pass == Pass::fit) {
                            accum[0] += static_cast<long long>(f0) * f0;
                            accum[1] += static_cast<long long>(f0) * f1;
                            accum[2] += static_cast<long long>(f1) * f1;
                            accum[3] += f0 * target;
                            accum[4] += f1 * target;
                        } else {
#pragma unroll
                            for (int k = 0; k < choices; ++k) {
                                const int d = target + center - projected<Depth>(center, f0, f1, proposals[k]);
                                accum[k] += d * d;
                            }
                            if (!set)
                                accum[choices] += target * target;
                        }
                    }
                }
                if (scale0 || scale1)
                    __syncthreads();
            }
        top = end;
    }

    if constexpr (pass == Pass::fit) {
        double m[5];
        for (int k = 0; k < 5; ++k)
            m[k] = double(block_sum(accum[k], warp_totals));
        if (threadIdx.x == 0) {
            const double regularize = fmax(1.0, (m[0] + m[2]) * 0.000001);
            m[0] += regularize;
            m[2] += regularize;
            const double det = m[0] * m[2] - m[1] * m[1];
            const int w0 = __double2int_rn(fmax(-96.0, fmin(31.0, 2048.0 * (m[2] * m[3] - m[1] * m[4]) / det)));
            const double w1 = 2048.0 * (m[0] * m[4] - m[1] * m[3]) / det;
            const int x1 = __double2int_rn(fmax(-32.0, fmin(95.0, 128.0 - w0 - w1)));
            fits[index * sets + set] = {{int8_t(w0), int8_t(scale1 ? x1 : 95)}, uint8_t(set), true};
        }
    }
    if constexpr (pass == Pass::measure) {
        for (int k = 0; k < choices; ++k) {
            const auto sum = block_sum(accum[k], warp_totals);
            if (threadIdx.x == 0)
                scores[index * scores_per_unit + set * choices + k] = sum;
        }
        if (!set) {
            const auto sum = block_sum(accum[choices], warp_totals);
            if (threadIdx.x == 0)
                scores[index * scores_per_unit + scores_per_unit - 1] = sum;
        }
    }
}

struct BitCount {
    int count = 0;
    __device__ void bit(int) { ++count; }
};

__global__ void choose_sgr(const SgrUnit *fits, const uint64_t *scores, int n, double lambda, SgrUnit *selected) {
    SgrUnit ref;
    for (int i = 0; i < n; ++i) {
        SgrUnit best;
        SgrUnit new_ref = ref;
        const auto *d = scores + i * scores_per_unit;
        double score = double(d[scores_per_unit - 1]) + lambda * 0.96;
        for (int set = 0; set < sets; ++set)
            for (int k = 0; k < choices; ++k) {
                const SgrUnit u = candidate(fits[i * sets + set], k);
                auto r = ref;
                BitCount bits;
                sgr_write_unit(bits, r, u);
                const double j = double(d[set * choices + k]) + lambda * (1.04 + bits.count);
                if (j < score) {
                    best = u;
                    new_ref = r;
                    score = j;
                }
            }
        selected[i] = best;
        ref = new_ref;
    }
}

template<int Depth, class Sample>
cudaError_t launch(const RestorationPlane &p, double penalty, std::vector<SgrUnit> &units, void *output,
                   int stride, cudaStream_t stream) {
    const int n = restoration_unit_count(p.width, p.unit_size) * restoration_unit_count(p.height, p.unit_size);
    if (penalty < 0 && units.size() != size_t(n))
        return cudaErrorInvalidValue;
    struct Scratch {
        cudaStream_t stream;
        SgrUnit *fits = nullptr, *selected = nullptr;
        uint64_t *scores = nullptr;
        ~Scratch() {
            if (fits) cudaFreeAsync(fits, stream);
            if (selected) cudaFreeAsync(selected, stream);
            if (scores) cudaFreeAsync(scores, stream);
        }
    } scratch{stream};
    auto e = cudaMallocAsync(&scratch.selected, size_t(n) * sizeof(SgrUnit), stream);
    if (e != cudaSuccess) return e;
    if (penalty >= 0) {
        units.resize(n);
        e = cudaMallocAsync(&scratch.fits, size_t(n) * sets * sizeof(SgrUnit), stream);
        if (e != cudaSuccess) return e;
        e = cudaMallocAsync(&scratch.scores, size_t(n) * scores_per_unit * sizeof(uint64_t), stream);
        if (e != cudaSuccess) return e;
        const dim3 grid(n, sets);
        sgr_units<Depth, Sample, Pass::fit><<<grid, threads, 0, stream>>>(p, scratch.fits, nullptr, nullptr, nullptr, 0);
        sgr_units<Depth, Sample, Pass::measure><<<grid, threads, 0, stream>>>(
            p, scratch.fits, scratch.scores, nullptr, nullptr, 0);
        choose_sgr<<<1, 1, 0, stream>>>(scratch.fits, scratch.scores, n, penalty, scratch.selected);
        e = cudaGetLastError();
        if (e != cudaSuccess) return e;
        e = cudaMemcpyAsync(units.data(), scratch.selected, size_t(n) * sizeof(SgrUnit), cudaMemcpyDeviceToHost, stream);
    } else {
        for (const auto &u : units)
            if (u.set >= sets || u.weight[0] < -96 || u.weight[0] > 31 || u.weight[1] < -32 || u.weight[1] > 95)
                return cudaErrorInvalidValue;
        e = cudaMemcpyAsync(scratch.selected, units.data(), size_t(n) * sizeof(SgrUnit), cudaMemcpyHostToDevice, stream);
    }
    if (e != cudaSuccess) return e;
    if (output) {
        sgr_units<Depth, Sample, Pass::apply><<<n, threads, 0, stream>>>(
            p, nullptr, nullptr, scratch.selected, static_cast<Sample *>(output), stride);
        e = cudaGetLastError();
        if (e != cudaSuccess) return e;
    }
    return cudaStreamSynchronize(stream);
}

} // namespace

cudaError_t sgr_plane(const RestorationPlane &p, double penalty, std::vector<SgrUnit> &units,
                      void *output, int output_stride, cudaStream_t stream) {
    if (!p.cdef || !p.deblocked || p.width < 1 || p.height < 1 || p.stripe_height < 1 ||
        p.stripe_offset < 0 || p.stripe_offset >= p.stripe_height || p.unit_size < p.stripe_height ||
        p.unit_size % p.stripe_height || p.cdef_stride < p.width || p.deblocked_stride < p.width ||
        (output && output_stride < p.width) || (penalty >= 0 && (!p.original || p.original_stride < p.width)))
        return cudaErrorInvalidValue;
    switch (p.bit_depth) {
    case 8: return launch<8, uint8_t>(p, penalty, units, output, output_stride, stream);
    case 10: return launch<10, uint16_t>(p, penalty, units, output, output_stride, stream);
    case 12: return launch<12, uint16_t>(p, penalty, units, output, output_stride, stream);
    default: return cudaErrorInvalidValue;
    }
}

} // namespace av1g
