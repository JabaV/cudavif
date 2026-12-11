#pragma once

#include "rc_luma_workers.cuh"
#include "rc_luma_order.h"

constexpr unsigned rc_pool_candidates = (GP_MAXK + 5) * 7;
constexpr int rc_pool_samples = 16 * 16;

struct RcLumaPoolScore {
    float J;
    uint16_t eob;
    uint8_t trial;
};

struct RcLumaPoolCandidate {
    float mode_bits;
    uint8_t prediction, mode, tx_type, intra_dir;
    RcLumaPoolScore score;
};

struct RcLumaPoolSlot {
    const int16_t *residuals;
    EvalIn eval;
    float lambda, quant_lambda;
    int using_qm, qm_level;
    unsigned count;
    RcLumaPoolCandidate candidates[rc_pool_candidates];
};

__device__ __forceinline__ EvalIn rc_pool_eval_in(const RcLumaPoolSlot &slot, const RcLumaPoolCandidate &candidate) {
    EvalIn e = slot.eval;
    e.txType = candidate.tx_type;
    e.intraDir = candidate.intra_dir;
    e.qm = av1g_qm(slot.using_qm, slot.qm_level, 0, e.txSz, e.txType);
    return e;
}

template <int G>
__device__ __noinline__ RcLumaPoolScore rc_price_pool_candidate(const int16_t *residual, float *tmp, int16_t *q,
                                                              const EvalIn e, int w, int h, const RcLanes<G> lanes,
                                                              float lambda, float quant_lambda, float mode_bits) {
    rc_fwd<G>(residual, tmp, w, h, e.txSz, e.txType, lanes);
    RcQuantChoice choice{};
    if (quant_lambda <= 0.f) {
        rc_quant_rate<8, G>(tmp, q, e, choice.result, w, h, lanes);
    } else {
        choice = rc_choose_quant_trial<8, G>(tmp, q, e, w, h, lanes, quant_lambda);
    }
    return {rc_luma_candidate_cost(choice.result, lambda, mode_bits), uint16_t(choice.result.eob), uint8_t(choice.trial)};
}

template <int G>
__device__ __forceinline__ void rc_replay_pool_levels(const int16_t *residual, float *tmp, int16_t *q, const EvalIn &e,
                                                      int w, int h, int trial, const RcLanes<G> &lanes) {
    rc_fwd<G>(residual, tmp, w, h, e.txSz, e.txType, lanes);
    rc_restore_levels<G>(tmp, q, rc_quant_trial(e, trial), w, h, lanes);
}

// Each candidate enters one queue. Half-warps grow from the front and full
// warps from the back of the same list. The prefix publishes both before work.
struct RcLumaPool {
    RcLumaPoolSlot *slots;
    unsigned *half_count;
    unsigned *ready;
    unsigned capacity;
};

struct RcLumaBridge {
    RcLumaPool pool;
    unsigned owner;
    bool emit;
};
