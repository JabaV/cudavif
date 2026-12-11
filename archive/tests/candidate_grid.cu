// Fixed-work scheduling experiment. Four frozen prediction residuals and four
// transform types per region, using the same production coefficient evaluator.
#include "kernels.h"
#include "rc_luma_order.h"
#include "rc_luma_pool.cuh"
#include "av1g/cdfctx.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <type_traits>
#include <vector>

const GpHostTables *gp_host_tables();
GP_DEFINE_TABLE_UPLOAD(candidate_grid_tables)

namespace {
constexpr int candidates = 16;

__host__ __device__ float mode_bits(int slot) { return .5f + (slot / 4) * .25f; }

template <int Side>
struct Score {
    float distortion, bits;
    int eob;
    int16_t levels[Side * Side];
};

void checked(cudaError_t code) {
    if (code != cudaSuccess)
        throw std::runtime_error(cudaGetErrorString(code));
}

template <int Side>
__device__ RcLumaTask make_task(const int16_t *residuals, int id) {
    const int region = id / candidates, k = id % candidates, mode = k / 4;
    const int types[] = {AV1G_DCT_DCT, AV1G_ADST_DCT, AV1G_DCT_ADST, AV1G_ADST_ADST};
    const int modes[] = {AV1G_DC_PRED, AV1G_V_PRED, AV1G_H_PRED, AV1G_PAETH_PRED};
    EvalIn e{};
    e.txSz = Side == 8 ? AV1G_TX_8X8 : AV1G_TX_16X16;
    e.txType = types[k % 4];
    e.intraDir = modes[mode];
    e.dcQ = av1g_dc_q<8>(48);
    e.acQ = av1g_ac_q<8>(48);
    e.qm = av1g_qm(1, 9, 0, e.txSz, e.txType);
    e.qmDist = e.qmRnd = 1;
    e.rnd = .375f;
    e.zbin = .656f;
    e.C = g_cost[av1g_coeff_cdf_q_ctx(48)];
    const float lambda = gp_lambda<8>(48, .65f);
    return {residuals + (region * 4 + mode) * Side * Side, e, uint32_t(id * Side * Side), 0.f, lambda, lambda};
}

template <int Side>
__global__ void prepare(const int16_t *residuals, RcLumaTask *tasks, int count) {
    const int id = blockIdx.x * blockDim.x + threadIdx.x;
    if (id < count) {
        auto task = make_task<Side>(residuals, id);
        task.mode_bits = mode_bits(id % candidates);
        tasks[id] = task;
    }
}

template <int Side>
__global__ void evaluate(const int16_t *residuals, Score<Side> *scores, int groups, bool rdoq = true) {
    __shared__ float scratch[4][Side * (Side + 1)];
    __shared__ int16_t q[4][Side * Side];
    const int warp = threadIdx.x / 32, lane = threadIdx.x % 32, region = blockIdx.x / groups;
    for (int k = (blockIdx.x % groups) * 4 + warp; k < candidates; k += 4 * groups) {
        auto &out = scores[region * candidates + k];
        const auto task = make_task<Side>(residuals, region * candidates + k);
        const auto result = rc_eval<8, 32>(task.residual, scratch[warp], q[warp], task.eval,
                                           Side, Side, rc_warp_lanes(), rdoq ? task.quant_lambda : 0.f);
        if (!lane) {
            out.distortion = result.D;
            out.bits = result.R;
            out.eob = result.eob;
        }
        for (int i = lane; i < Side * Side; i += 32)
            out.levels[i] = q[warp][i];
        __syncwarp();
    }
}

template <int Side, int G>
__global__ void verify_trial_replay(const RcLumaTask *tasks, const uint32_t *ready, int count, const Score<Side> *expected,
                                    uint32_t *mismatches, bool rdoq) {
    constexpr int slots = 128 / G;
    __shared__ float tmp[slots][Side * (Side + 1)];
    __shared__ int16_t q[slots][Side * Side];
    const int group = threadIdx.x / G, item = blockIdx.x * slots + group;
    if (item >= count) return;
    const RcLanes<G> lanes = [] {
        if constexpr (G == 16) return rc_half_lanes();
        else return rc_warp_lanes();
    }();
    const unsigned id = ready[item];
    const auto &task = tasks[id];
    const auto out = rc_price_pool_candidate(task.residual, tmp[group], q[group], task.eval, Side, Side, lanes,
                                             task.lambda, rdoq ? task.quant_lambda : 0.f, task.mode_bits);
    rc_replay_pool_levels(task.residual, tmp[group], q[group], task.eval, Side, Side, out.trial, lanes);
    const auto &ref = expected[id];
    bool different = false;
    if (lanes.l == 0) {
        const float J = fmaf(task.lambda, __fadd_rn(ref.bits, task.mode_bits), ref.distortion);
        different = __float_as_uint(J) != __float_as_uint(out.J) || ref.eob != out.eob;
    }
    for (int i = lanes.l; i < Side * Side; i += G) different |= ref.levels[i] != q[group][i];
    if (__any_sync(lanes.m, different) && lanes.l == 0) atomicAdd(mismatches, 1u);
}

template <bool LegacyWarpOrder, typename Result>
__global__ void choose(const Result *scores, int *winners) {
    const int r = blockIdx.x, lane = threadIdx.x;
    float cost = GP_INF;
    if (lane < candidates) {
        const auto &s = scores[r * candidates + lane];
        if constexpr (std::is_same_v<Result, RcLumaScore>) {
            cost = s.J;
        } else {
            const float bits = LegacyWarpOrder ? __fadd_rn(s.bits, mode_bits(lane)) : s.bits;
            cost = fmaf(gp_lambda<8>(48, .65f), bits, s.distortion);
        }
    }
    int chosen = lane;
    for (int step = 16; step; step >>= 1) {
        const float other = __shfl_down_sync(0xffffffff, cost, step);
        const int index = __shfl_down_sync(0xffffffff, chosen, step);
        const auto order = LegacyWarpOrder ? rc_luma_order(index, index) : uint64_t(index);
        const auto best = LegacyWarpOrder ? rc_luma_order(chosen, chosen) : uint64_t(chosen);
        if (index < candidates && (chosen >= candidates || rc_luma_precedes(other, order, cost, best))) {
            cost = other;
            chosen = index;
        }
    }
    if (!lane) winners[r] = chosen;
}

int paeth(int l, int t, int tl) {
    const int p = l + t - tl;
    const int dl = std::abs(p - l), dt = std::abs(p - t), dtl = std::abs(p - tl);
    return dl <= dt && dl <= dtl ? l : (dt <= dtl ? t : tl);
}

template <int side>
int measure(const char *path, int w, int h, int regions, bool pool) {
    constexpr int area = side * side;
    if (w <= side + 1 || h <= side + 1 || int64_t(w) * h > (1ll << 30))
        throw std::invalid_argument("invalid image size");
    if (regions < 1 || regions > 4096)
        throw std::invalid_argument("invalid number of regions");
    std::vector<uint8_t> luma(size_t(w) * h);
    if (!std::ifstream(path, std::ios::binary).read(reinterpret_cast<char *>(luma.data()), luma.size()))
        throw std::runtime_error("missing 8-bit luma input");
    std::vector<int16_t> residuals(regions * 4 * area);
    for (int r = 0; r < regions; ++r) {
        const int x = 1 + (53 * r + 31) % (w - side - 1), y = 1 + (97 * r + 17) % (h - side - 1);
        const auto *src = luma.data() + size_t(y) * w + x;
        int sum = 0;
        for (int k = 0; k < side; ++k) sum += src[k - w] + src[k * w - 1];
        const int dc = (sum + side) / (2 * side);
        for (int j = 0; j < side; ++j) {
            for (int i = 0; i < side; ++i) {
                const int l = src[j * w - 1], t = src[i - w];
                const int values[] = {dc, t, l, paeth(l, t, src[-w - 1])};
                for (int mode = 0; mode < 4; ++mode)
                    residuals[(r * 4 + mode) * area + j * side + i] = int(src[j * w + i]) - values[mode];
            }
        }
    }
    char error[256]{};
    if (gp_init_tables(error, sizeof(error)) || candidate_grid_tables(gp_host_tables()))
        throw std::runtime_error(std::string("table initialization: ") + error);
    int16_t *d_input;
    Score<side> *d_scores;
    int *d_winners;
    const size_t out_bytes = regions * candidates * sizeof(Score<side>);
    checked(cudaMalloc(&d_input, residuals.size() * sizeof(int16_t)));
    checked(cudaMalloc(&d_scores, out_bytes));
    checked(cudaMalloc(&d_winners, regions * sizeof(int)));
    checked(cudaMemcpy(d_input, residuals.data(), residuals.size() * sizeof(int16_t), cudaMemcpyHostToDevice));
    auto launch = [&](int groups) {
        evaluate<side><<<regions * groups, 128>>>(d_input, d_scores, groups);
        choose<false><<<regions, 32>>>(d_scores, d_winners);
        checked(cudaGetLastError());
    };
    std::vector<Score<side>> reference(regions * candidates), measured(reference.size());
    std::vector<int> winners(regions), current(regions);
    for (int g : {1, 2, 4}) {
        launch(g);
        checked(cudaMemcpy(measured.data(), d_scores, out_bytes, cudaMemcpyDeviceToHost));
        checked(cudaMemcpy(current.data(), d_winners, regions * sizeof(int), cudaMemcpyDeviceToHost));
        if (g != 1 && (std::memcmp(reference.data(), measured.data(), out_bytes) || winners != current))
            throw std::runtime_error("candidate results or winner changed");
        reference = measured;
        winners = current;
    }
    if (pool) {
        constexpr int lanes = side == 8 ? 16 : 32;
        constexpr int slots = 128 / lanes;
        const int count = regions * candidates;
        RcLumaTask *tasks;
        RcLumaScore *scores;
        uint32_t *ready;
        int16_t *levels;
        checked(cudaMalloc(&tasks, count * sizeof(*tasks)));
        checked(cudaMalloc(&scores, count * sizeof(*scores)));
        checked(cudaMalloc(&ready, count * sizeof(*ready)));
        checked(cudaMalloc(&levels, size_t(count) * area * sizeof(*levels)));
        std::vector<uint32_t> order(count);
        // Transpose the region-major task IDs. A worker CTA may now receive
        // candidates of several unrelated leaves, with no ownership link.
        for (int k = 0; k < candidates; ++k)
            for (int r = 0; r < regions; ++r)
                order[k * regions + r] = r * candidates + k;
        checked(cudaMemcpy(ready, order.data(), count * sizeof(*ready), cudaMemcpyHostToDevice));
        auto launch_pool = [&] {
            prepare<side><<<(count + 127) / 128, 128>>>(d_input, tasks, count);
            rc_luma_workers<side, side, lanes><<<(count + slots - 1) / slots, 128>>>(tasks, ready, count, scores, levels);
            choose<true><<<regions, 32>>>(scores, d_winners);
            checked(cudaGetLastError());
        };
        auto launch_baseline = [&] {
            evaluate<side><<<regions * 4, 128>>>(d_input, d_scores, 4);
            choose<true><<<regions, 32>>>(d_scores, d_winners);
            checked(cudaGetLastError());
        };
        launch_pool();
        std::vector<RcLumaScore> pooled(count);
        std::vector<int16_t> pooled_levels(size_t(count) * area);
        checked(cudaMemcpy(pooled.data(), scores, count * sizeof(*scores), cudaMemcpyDeviceToHost));
        checked(cudaMemcpy(pooled_levels.data(), levels, pooled_levels.size() * sizeof(*levels), cudaMemcpyDeviceToHost));
        checked(cudaMemcpy(current.data(), d_winners, regions * sizeof(int), cudaMemcpyDeviceToHost));
        launch_baseline();
        checked(cudaMemcpy(winners.data(), d_winners, regions * sizeof(int), cudaMemcpyDeviceToHost));
        if (current != winners)
            throw std::runtime_error("worker pool changed legacy winners");
        for (int id = 0; id < count; ++id) {
            const auto &old = reference[id];
            const auto &out = pooled[id];
            const float J = std::fma(gp_lambda<8>(48, .65f), old.bits + mode_bits(id % candidates), old.distortion);
            if (std::memcmp(&J, &out.J, sizeof(float)) || std::memcmp(&old.distortion, &out.D, sizeof(float)) ||
                std::memcmp(&old.bits, &out.R, sizeof(float)) ||
                old.eob != out.eob || !std::equal(old.levels, old.levels + area, pooled_levels.data() + size_t(id) * area))
                throw std::runtime_error("worker pool changed candidate levels or costs");
        }
        uint32_t *trial_errors;
        checked(cudaMalloc(&trial_errors, sizeof(*trial_errors)));
        checked(cudaMemset(trial_errors, 0, sizeof(*trial_errors)));
        verify_trial_replay<side, lanes><<<(count + slots - 1) / slots, 128>>>(tasks, ready, count, d_scores,
                                                                               trial_errors, true);
        evaluate<side><<<regions * 4, 128>>>(d_input, d_scores, 4, false);
        verify_trial_replay<side, lanes><<<(count + slots - 1) / slots, 128>>>(tasks, ready, count, d_scores,
                                                                               trial_errors, false);
        checked(cudaGetLastError());
        uint32_t trial_differences;
        checked(cudaMemcpy(&trial_differences, trial_errors, sizeof(*trial_errors), cudaMemcpyDeviceToHost));
        checked(cudaFree(trial_errors));
        if (trial_differences) throw std::runtime_error("replaying quantization changed scores or levels");
        std::cerr << "Detached workers matched " << count << " candidates and " << regions << " legacy winners\n";
        cudaEvent_t begin, end;
        checked(cudaEventCreate(&begin));
        checked(cudaEventCreate(&end));
        std::array<std::vector<float>, 2> pool_times;
        for (int round = 0; round < 36; ++round) {
            for (int j = 0; j < 2; ++j) {
                const int layout = (round + j) % 2;
                checked(cudaEventRecord(begin));
                if (layout == 0) launch_baseline();
                else launch_pool();
                checked(cudaEventRecord(end));
                checked(cudaEventSynchronize(end));
                float ms;
                checked(cudaEventElapsedTime(&ms, begin, end));
                if (round >= 5) pool_times[layout].push_back(ms);
            }
        }
        for (auto &t : pool_times) std::sort(t.begin(), t.end());
        std::cerr << "Ready regions " << regions << ", TX " << side << 'x' << side
                  << ", baseline median " << pool_times[0][15] << " ms, pool median " << pool_times[1][15] << " ms\n";
        checked(cudaEventDestroy(begin));
        checked(cudaEventDestroy(end));
        checked(cudaFree(levels));
        checked(cudaFree(ready));
        checked(cudaFree(scores));
        checked(cudaFree(tasks));
    }
    cudaEvent_t begin, end;
    checked(cudaEventCreate(&begin));
    checked(cudaEventCreate(&end));
    std::array<std::vector<float>, 3> times;
    for (int round = 0; round < 36; ++round) {
        for (int j = 0; j < 3; ++j) {
            const int i = (j + round) % 3;
            checked(cudaEventRecord(begin));
            launch(1 << i);
            checked(cudaEventRecord(end));
            checked(cudaEventSynchronize(end));
            float ms;
            checked(cudaEventElapsedTime(&ms, begin, end));
            if (round >= 5) times[i].push_back(ms);
        }
    }
    std::cout << "grid,threads,regions,candidates_per_region,repeats,p10_ms,median_ms,p90_ms\n";
    for (int i = 0; i < 3; ++i) {
        auto &t = times[i];
        std::sort(t.begin(), t.end());
        std::cout << (regions << i) << ",128," << regions << ',' << candidates << ',' << t.size() << ','
                  << t[3] << ',' << t[15] << ',' << t[27] << '\n';
    }
    checked(cudaEventDestroy(begin));
    checked(cudaEventDestroy(end));
    checked(cudaFree(d_winners));
    checked(cudaFree(d_scores));
    checked(cudaFree(d_input));
    return 0;
}
} // namespace

int main(int argc, char **argv) {
    if (argc < 4 || argc > 7) return 2;
    try {
        const int w = std::stoi(argv[2]), h = std::stoi(argv[3]);
        const int regions = argc >= 5 ? std::stoi(argv[4]) : 48;
        const int side = argc >= 6 ? std::stoi(argv[5]) : 16;
        const bool pool = argc == 7;
        if (pool && std::string(argv[6]) != "--pool") return 2;
        if (side == 8) return measure<8>(argv[1], w, h, regions, pool);
        if (side == 16) return measure<16>(argv[1], w, h, regions, pool);
        return 2;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
