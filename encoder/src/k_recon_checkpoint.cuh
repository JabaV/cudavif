#pragma once

// Included by the optional 8-bit 4:4:4 module to use its already prepared tables.

namespace {
template <RcPass Pass>
__global__ void k_recon_checkpoint(GpBatch batch, GpParams params, const uint32_t *list, RcCheckpoint *states, int cut,
                                   RcLumaPool pool) {
    __shared__ RcShared<8> shared;
    rc_superblock<0, 8, Pass>(batch, params, list[blockIdx.x], shared, states + blockIdx.x, cut, pool);
}

template <int G>
__device__ __forceinline__ void rc_run_pool_candidate(const RcLumaPool &pool, unsigned id, float *tmp, int16_t *q,
                                                       const RcLanes<G> &lanes) {
    auto &slot = pool.slots[id / rc_pool_candidates];
    auto &candidate = slot.candidates[id % rc_pool_candidates];
    const EvalIn e = rc_pool_eval_in(slot, candidate);
    const int w = av1g_tx_w(e.txSz), h = av1g_tx_h(e.txSz);
    const auto *residual = slot.residuals + size_t(candidate.prediction) * w * h;
    const auto score = rc_price_pool_candidate(residual, tmp, q, e, w, h, lanes,
                                               slot.lambda, slot.quant_lambda, candidate.mode_bits);
    if (lanes.l == 0) candidate.score = score;
}

__global__ void k_recon_luma_pool(RcLumaPool pool) {
    __shared__ float tmp[RC_NW][16 * 17];
    __shared__ int16_t q[RC_NW][rc_pool_samples];
    const unsigned warp = threadIdx.x >> 5, half = (threadIdx.x >> 4) & 1;
    const unsigned halves = pool.half_count[0], half_warps = (halves + 1) / 2;
    const unsigned total_warps = half_warps + pool.half_count[1];
    for (unsigned item = blockIdx.x * RC_NW + warp; item < total_warps; item += gridDim.x * RC_NW) {
        if (item < half_warps) {
            const unsigned index = 2 * item + half;
            if (index < halves)
                rc_run_pool_candidate(pool, pool.ready[index], tmp[warp] + half * 8 * 9,
                                      q[warp] + half * 8 * 8, rc_half_lanes());
        } else {
            const unsigned id = pool.ready[pool.capacity - 1 - (item - half_warps)];
            rc_run_pool_candidate(pool, id, tmp[warp], q[warp], rc_warp_lanes());
        }
        __syncwarp();
    }
}
}

size_t gp_recon_checkpoint_bytes() { return sizeof(RcCheckpoint); }

size_t gp_recon_luma_pool_bytes(size_t owners) {
    return owners * (sizeof(RcLumaPoolSlot) + rc_pool_candidates * sizeof(unsigned)) + 2 * sizeof(unsigned);
}

cudaError_t gp_launch_recon_checkpoint(const GpBatch &batch, const GpParams &params, const uint32_t *list,
                                       uint32_t count, void *memory, int cut, void *pool_memory, cudaStream_t stream) {
    if (!count) return cudaSuccess;
    auto *states = static_cast<RcCheckpoint *>(memory);
    RcLumaPool pool{};
    if (pool_memory) {
        pool.slots = static_cast<RcLumaPoolSlot *>(pool_memory);
        pool.half_count = reinterpret_cast<unsigned *>(pool.slots + count);
        pool.ready = pool.half_count + 2;
        pool.capacity = count * rc_pool_candidates;
        const auto status = cudaMemsetAsync(pool.half_count, 0, 2 * sizeof(*pool.half_count), stream);
        if (status != cudaSuccess) return status;
    }
    k_recon_checkpoint<RcPass::Prefix><<<count, RC_NT, 0, stream>>>(batch, params, list, states, cut, pool);
    auto status = cudaGetLastError();
    if (status != cudaSuccess) return status;
    if (pool_memory) {
        const unsigned workers = count <= 256 ? 2 * count : 512;
        k_recon_luma_pool<<<workers, RC_NT, 0, stream>>>(pool);
        status = cudaGetLastError();
        if (status != cudaSuccess) return status;
    }
    k_recon_checkpoint<RcPass::Suffix><<<count, RC_NT, 0, stream>>>(batch, params, list, states, cut, pool);
    return cudaGetLastError();
}
