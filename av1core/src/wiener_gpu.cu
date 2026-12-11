#include "restoration_gpu.cuh"

#include <cuda_runtime.h>
#include <cstddef>

namespace av1g {
namespace {

constexpr int thread_count = 128;
constexpr int candidate_count = 12;
constexpr int patch_width = 32;
constexpr int patch_height = 4;

template<class Sample>
__global__ void fit_wiener(RestorationPlane p, float *fit) {
    constexpr int terms = 27; // upper triangle of a 6x6 normal matrix and its right side
    __shared__ float warp_sums[4][terms];
    const int tid = threadIdx.x, lane = tid & 31, warp = tid >> 5;
    const RestorationBounds unit = unit_bounds(p, blockIdx.x);
    const int cols = (unit.x1 - unit.x0 + 1) / 2, rows = (unit.y1 - unit.y0 + 1) / 2;
    float a[terms]{};
    const auto *original = static_cast<const Sample *>(p.original);
    for (int k = tid; k < cols * rows; k += thread_count) {
        const int x = unit.x0 + 2 * (k % cols), y = unit.y0 + 2 * (k / cols);
        const RestorationBounds band = band_bounds(p, y);
        const int c = reference_sample<Sample>(p, band, x, y);
        const float target = float(original[size_t(y) * p.original_stride + x] - c);
        float f[6];
        for (int t = 0; t < 3; ++t) {
            const int d = 3 - t;
            f[t] = (p.chroma && t == 0) ? 0.f : float(reference_sample<Sample>(p, band, x - d, y) +
                                                     reference_sample<Sample>(p, band, x + d, y) - 2 * c);
            f[t + 3] = (p.chroma && t == 0) ? 0.f : float(reference_sample<Sample>(p, band, x, y - d) +
                                                         reference_sample<Sample>(p, band, x, y + d) - 2 * c);
        }
        int pos = 0;
#pragma unroll
        for (int i = 0; i < 6; ++i) {
#pragma unroll
            for (int j = i; j < 6; ++j)
                a[pos++] += f[i] * f[j];
            a[21 + i] += f[i] * target;
        }
    }
#pragma unroll
    for (int i = 0; i < terms; ++i) {
        for (int step = 16; step; step /= 2)
            a[i] += __shfl_down_sync(0xffffffff, a[i], step);
        if (lane == 0) warp_sums[warp][i] = a[i];
    }
    __syncthreads();
    if (tid != 0)
        return;

    double m[6][7]{};
    const auto sum = [&](int i) {
        return double(warp_sums[0][i]) + warp_sums[1][i] + warp_sums[2][i] + warp_sums[3][i];
    };
    int pos = 0;
    double trace = 0.0;
    for (int i = 0; i < 6; ++i) {
        for (int j = i; j < 6; ++j)
            m[i][j] = m[j][i] = sum(pos++);
        m[i][6] = 128.0 * sum(21 + i);
        trace += m[i][i];
    }
    for (int i = 0; i < 6; ++i)
        m[i][i] += fmax(1.0, trace * 1e-5);
    for (int i = 0; i < 6; ++i)
        for (int j = i + 1; j < 6; ++j) {
            const double weight = m[j][i] / m[i][i];
            for (int k = i + 1; k <= 6; ++k)
                m[j][k] -= weight * m[i][k];
        }
    auto *out = fit + blockIdx.x * 6;
    for (int i = 5; i >= 0; --i) {
        for (int j = i + 1; j < 6; ++j)
            m[i][6] -= m[i][j] * out[j];
        out[i] = float(m[i][6] / m[i][i]);
    }
}

__device__ WienerUnit make_candidate(const RestorationPlane &p, int index, const float *fit) {
    constexpr float scales[candidate_count][2] = {
        {0,0}, {0.35f,0.35f}, {0.55f,0.55f}, {0.75f,0.75f}, {1,1}, {1.25f,1.25f}, {1.6f,1.6f},
        {1,0}, {0,1}, {1,0.6f}, {0.6f,1}, {1.2f,0.8f}};
    constexpr int low[3] = {-5,-23,-17};
    WienerUnit result;
    for (int t = 0; t < 3; ++t) {
        const int hi = low[t] + (1 << (t + 4)) - 1;
        if (p.chroma && t == 0)
            result.taps.x[t] = result.taps.y[t] = 0;
        else {
            const auto tap = [&](int k, float scale) {
                return (int8_t)__float2int_rn(fminf(float(hi), fmaxf(float(low[t]), fit[k] * scale)));
            };
            result.taps.x[t] = tap(t, scales[index][0]);
            result.taps.y[t] = tap(t + 3, scales[index][1]);
        }
        result.enabled |= result.taps.x[t] != 0 || result.taps.y[t] != 0;
    }
    return result;
}

template<int Depth, class Sample, bool Evaluate>
__global__ void wiener_units(RestorationPlane p, const float *fits, uint64_t *errors, WienerUnit *selected,
                             Sample *output, int output_stride) {
    constexpr int round0 = 3 + (Depth > 10 ? Depth - 10 : 0), round1 = 14 - round0;
    constexpr int maximum = (1 << Depth) - 1, mid_max = (1 << (Depth + 8 - round0)) - 1;
    __shared__ uint16_t middle[patch_height + 6][patch_width];
    __shared__ uint64_t sum[thread_count];
    const int tid = threadIdx.x, unit_index = blockIdx.x;
    const RestorationBounds unit = unit_bounds(p, unit_index);
    const WienerUnit choice = Evaluate ? make_candidate(p, blockIdx.y, fits + unit_index * 6) : selected[unit_index];
    uint64_t error = 0;
    const auto save = [&](int x, int y, int value) {
        if constexpr (Evaluate) {
            const int diff = int(static_cast<const Sample *>(p.original)[size_t(y) * p.original_stride + x]) - value;
            error += diff * diff;
        } else
            output[size_t(y) * output_stride + x] = (Sample)value;
    };
    if (!choice.enabled) {
        const int w = unit.x1 - unit.x0;
        for (int i = tid; i < w * (unit.y1 - unit.y0); i += thread_count) {
            const int x = unit.x0 + i % w, y = unit.y0 + i / w;
            save(x, y, static_cast<const Sample *>(p.cdef)[size_t(y) * p.cdef_stride + x]);
        }
    } else {
        for (int y = unit.y0; y < unit.y1;) {
            const RestorationBounds band = band_bounds(p, y);
            const int h = min(patch_height, min(unit.y1, band.y1) - y);
            for (int x = unit.x0; x < unit.x1; x += patch_width) {
                const int w = min(patch_width, unit.x1 - x);
                for (int i = tid; i < (h + 6) * patch_width; i += thread_count) {
                    const int u = i % patch_width, v = i / patch_width;
                    if (u < w) {
                        const int abs_x = x + u, abs_y = y + v - 3;
                        const int c = reference_sample<Sample>(p, band, abs_x, abs_y);
                        int value = (c << 7) + (1 << (Depth + 6));
#pragma unroll
                        for (int t = 0; t < 3; ++t) {
                            const int d = 3 - t;
                            value += choice.taps.x[t] * (reference_sample<Sample>(p, band, abs_x - d, abs_y) +
                                                         reference_sample<Sample>(p, band, abs_x + d, abs_y) - 2 * c);
                        }
                        value = (value + (1 << (round0 - 1))) >> round0;
                        middle[v][u] = min(mid_max, max(0, value));
                    }
                }
                __syncthreads();
                const int u = tid % patch_width, v = tid / patch_width;
                if (u < w && v < h) {
                    const int c = middle[v + 3][u];
                    int value = (c << 7) - (1 << (Depth + round1 - 1));
#pragma unroll
                    for (int t = 0; t < 3; ++t) {
                        const int d = 3 - t;
                        value += choice.taps.y[t] * (middle[v + 3 - d][u] + middle[v + 3 + d][u] - 2 * c);
                    }
                    value = (value + (1 << (round1 - 1))) >> round1;
                    save(x + u, y + v, min(maximum, max(0, value)));
                }
                __syncthreads();
            }
            y += h;
        }
    }
    if constexpr (Evaluate) {
        sum[tid] = error;
        __syncthreads();
        for (int step = thread_count / 2; step > 0; step /= 2) {
            if (tid < step) sum[tid] += sum[tid + step];
            __syncthreads();
        }
        if (tid == 0)
            errors[unit_index * candidate_count + blockIdx.y] = sum[0];
    }
}

struct CountBits {
    int count = 0;
    __device__ void bit(int) { ++count; }
};

// Keep RD selection in unit order so the tap predictor follows selected units.
// The per-unit flag is estimated using the initial Wiener CDF.
__global__ void choose_wiener(RestorationPlane p, const float *fit, const uint64_t *error, int n,
                               double lambda, WienerUnit *selected) {
    WienerTaps prev;
    for (int i = 0; i < n; ++i) {
        WienerUnit best = make_candidate(p, 0, fit + i * 6);
        double score = double(error[i * candidate_count]) + lambda * 1.50;
        for (int candidate = 1; candidate < candidate_count; ++candidate) {
            const auto plan = make_candidate(p, candidate, fit + i * 6);
            if (!plan.enabled)
                continue;
            CountBits bits;
            wiener_write_taps(bits, prev, plan.taps, p.chroma);
            const double j = double(error[i * candidate_count + candidate]) + lambda * (0.63 + bits.count);
            if (j < score) {
                score = j;
                best = plan;
            }
        }
        if (best.enabled) prev = best.taps;
        selected[i] = best;
    }
}

template<int Depth, class Sample>
cudaError_t launch(const RestorationPlane &p, double penalty, std::vector<WienerUnit> &units, void *out,
                   int stride, cudaStream_t stream) {
    const int n = restoration_unit_count(p.width, p.unit_size) * restoration_unit_count(p.height, p.unit_size);
    if (penalty < 0 && units.size() != (size_t)n)
        return cudaErrorInvalidValue;
    struct Scratch {
        float *fit = nullptr;
        uint64_t *score = nullptr;
        WienerUnit *selected = nullptr;
        cudaStream_t stream;
        ~Scratch() {
            if (fit) cudaFreeAsync(fit, stream);
            if (score) cudaFreeAsync(score, stream);
            if (selected) cudaFreeAsync(selected, stream);
        }
    } scratch{nullptr, nullptr, nullptr, stream};
    auto status = cudaMallocAsync(&scratch.selected, n * sizeof(WienerUnit), stream);
    if (status != cudaSuccess) return status;
    if (penalty >= 0) {
        units.resize(n);
        status = cudaMallocAsync(&scratch.fit, n * 6 * sizeof(float), stream);
        if (status != cudaSuccess) return status;
        status = cudaMallocAsync(&scratch.score, n * candidate_count * sizeof(uint64_t), stream);
        if (status != cudaSuccess) return status;
        fit_wiener<Sample><<<n, thread_count, 0, stream>>>(p, scratch.fit);
        wiener_units<Depth, Sample, true><<<dim3(n, candidate_count), thread_count, 0, stream>>>(
            p, scratch.fit, scratch.score, scratch.selected, nullptr, 0);
        choose_wiener<<<1, 1, 0, stream>>>(p, scratch.fit, scratch.score, n, penalty, scratch.selected);
        status = cudaGetLastError();
        if (status != cudaSuccess) return status;
        status = cudaMemcpyAsync(units.data(), scratch.selected, n * sizeof(WienerUnit), cudaMemcpyDeviceToHost, stream);
    } else
        status = cudaMemcpyAsync(scratch.selected, units.data(), n * sizeof(WienerUnit), cudaMemcpyHostToDevice, stream);
    if (status != cudaSuccess) return status;
    if (out) {
        wiener_units<Depth, Sample, false><<<n, thread_count, 0, stream>>>(
            p, nullptr, nullptr, scratch.selected, static_cast<Sample *>(out), stride);
        status = cudaGetLastError();
        if (status != cudaSuccess) return status;
    }
    return cudaStreamSynchronize(stream);
}

} // namespace

cudaError_t wiener_plane(const RestorationPlane &p, double penalty, std::vector<WienerUnit> &units,
                         void *output, int output_stride, cudaStream_t stream) {
    switch (p.bit_depth) {
    case 8: return launch<8, uint8_t>(p, penalty, units, output, output_stride, stream);
    case 10: return launch<10, uint16_t>(p, penalty, units, output, output_stride, stream);
    case 12: return launch<12, uint16_t>(p, penalty, units, output, output_stride, stream);
    default: return cudaErrorInvalidValue;
    }
}

} // namespace av1g
