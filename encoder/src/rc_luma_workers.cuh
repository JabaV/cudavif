#pragma once

#include "rc_eval.cuh"

// Pointers in a published task refer to immutable device storage through the
// end of the worker launch. The owner of the leaf retains mode and TX indices.
struct RcLumaTask {
    const int16_t *residual;
    EvalIn eval;
    uint32_t levels_offset;
    float mode_bits;
    float lambda;
    float quant_lambda;
};

struct RcLumaScore {
    float J, D, R;
    int eob;
};

template <int G>
__device__ __forceinline__ RcLumaScore rc_evaluate_luma_task(const RcLumaTask &task, float *tmp, int16_t *q,
                                                           int w, int h, const RcLanes<G> &lanes) {
    const auto result = rc_eval<8, G>(task.residual, tmp, q, task.eval, w, h, lanes, task.quant_lambda);
    return {rc_luma_candidate_cost(result, task.lambda, task.mode_bits), result.D, result.R, result.eob};
}

// One list per shape and lane count. Each task appears once and owns a
// disjoint range in the levels pool. Results can be consumed in logical order.
template <int W, int H, int G>
__global__ void rc_luma_workers(const RcLumaTask *tasks, const uint32_t *ready, uint32_t count,
                                RcLumaScore *scores, int16_t *levels) {
    static_assert(W <= 16 && H <= 16);
    static_assert(G == 32 || (G == 16 && W <= 8 && H <= 8));
    constexpr int groups = 128 / G;
    __shared__ float tmp[groups][H * (W + 1)];
    __shared__ int16_t q[groups][W * H];
    const int group = threadIdx.x / G;
    const uint32_t item = blockIdx.x * groups + group;
    if (item >= count) return;

    const RcLanes<G> lanes = [] {
        if constexpr (G == 16) return rc_half_lanes();
        else return rc_warp_lanes();
    }();
    const uint32_t id = ready[item];
    const RcLumaTask &task = tasks[id];
    const auto result = rc_evaluate_luma_task(task, tmp[group], q[group], W, H, lanes);
    if (lanes.l == 0) scores[id] = result;
    for (int i = lanes.l; i < W * H; i += G)
        levels[size_t(task.levels_offset) + i] = q[group][i];
}
