#include <cuda/atomic>

#include "kernels.h"
#include "k_recon.cuh"

GP_DEFINE_TABLE_UPLOAD(gp_upload_tables_recon_queue)

namespace {
using Atomic = cuda::atomic_ref<uint32_t, cuda::thread_scope_device>;
constexpr uint32_t empty_slot = ~uint32_t{0};

struct Queue {
    uint32_t *next_ticket;
    uint32_t *tail;
    uint32_t *slots;       // nSb append-only ready slots
    uint32_t *pending;     // nSb predecessor counts
};

__device__ void publish(Queue q, uint32_t sb) {
    const uint32_t slot = Atomic(*q.tail).fetch_add(1, cuda::memory_order_relaxed);
    Atomic(q.slots[slot]).store(sb, cuda::memory_order_release);
}

__global__ void init_queue(GpBatch batch, Queue q) {
    const uint32_t sb = blockIdx.x * blockDim.x + threadIdx.x;
    if (sb >= batch.nSb)
        return;
    const auto &image = batch.img[batch.sbImg[sb]];
    const uint32_t rel = sb - image.sbBase;
    const int x = (rel % image.sbCols) * 64, y = (rel / image.sbCols) * 64;
    const TileBox tile = tile_of(image, x, y);
    const uint32_t count = (x > tile.x0) + (y > tile.y0);
    q.pending[sb] = count;
    if (count == 0)
        publish(q, sb);
}

__device__ void finish(Queue q, uint32_t sb) {
    // The last predecessor's acquire observes releases from both predecessor CTAs.
    if (Atomic(q.pending[sb]).fetch_sub(1, cuda::memory_order_acq_rel) == 1)
        publish(q, sb);
}

__global__ void __launch_bounds__(RC_NT, 4) recon_queue(GpBatch batch, GpParams params, Queue q) {
    __shared__ RcShared<8> state;
    __shared__ uint32_t current;
    for (;;) {
        if (threadIdx.x == 0) {
            const uint32_t ticket = Atomic(*q.next_ticket).fetch_add(1, cuda::memory_order_relaxed);
            current = empty_slot;
            if (ticket < batch.nSb) {
                uint32_t ready;
                while ((ready = Atomic(q.slots[ticket]).load(cuda::memory_order_acquire)) == empty_slot)
                    __nanosleep(64);
                current = ready;
            }
        }
        __syncthreads();
        const uint32_t sb = current;
        if (sb == empty_slot)
            return;
        rc_superblock<0, 8>(batch, params, sb, state);
        // All reconstruction and context maps written by this CTA must
        // precede publishing successors or starting another superblock.
        __syncthreads();
        if (threadIdx.x == 0) {
            const auto &image = batch.img[batch.sbImg[sb]];
            const uint32_t rel = sb - image.sbBase;
            const int x = (rel % image.sbCols) * 64, y = (rel / image.sbCols) * 64;
            const TileBox tile = tile_of(image, x, y);
            const bool right = x + 64 < tile.x1;
            if (right)
                finish(q, sb + 1);
            if (y + 64 < tile.y1) {
                if (x > tile.x0)
                    finish(q, sb + image.sbCols - 1);
                if (!right)
                    finish(q, sb + image.sbCols);
            }
        }
        __syncthreads();
    }
}
} // namespace

cudaError_t gp_launch_recon_queue(GpBatch batch, const GpParams &params, cudaStream_t stream, size_t &bytes) {
    int device, sms, blocks_per_sm;
    cudaError_t status = cudaGetDevice(&device);
    if (status == cudaSuccess)
        status = cudaDeviceGetAttribute(&sms, cudaDevAttrMultiProcessorCount, device);
    if (status == cudaSuccess)
        status = cudaOccupancyMaxActiveBlocksPerMultiprocessor(&blocks_per_sm, recon_queue, RC_NT, 0);
    if (status != cudaSuccess)
        return status;
    if (blocks_per_sm <= 0)
        return cudaErrorLaunchOutOfResources;
    const uint32_t workers = min(batch.nSb, uint32_t(sms * blocks_per_sm));
    const size_t qbytes = (2 * size_t(batch.nSb) + 2) * sizeof(uint32_t);
    uint32_t *storage = nullptr;
    status = cudaMallocAsync(&storage, qbytes, stream);
    if (status != cudaSuccess)
        return status;
    // Reuse one scratch slice per resident worker. The caller's wavefront
    // scratch has a separate lifetime and may be smaller than this grid.
    const size_t scratch_bytes = workers * RC_CTA_BIG_BYTES;
    batch.bigScratch = nullptr;
    status = cudaMallocAsync(&batch.bigScratch, scratch_bytes, stream);
    if (status == cudaSuccess)
        status = cudaMemsetAsync(storage, 0, 2 * sizeof(uint32_t), stream);
    if (status == cudaSuccess)
        status = cudaMemsetAsync(storage + 2, 0xff, batch.nSb * sizeof(uint32_t), stream);
    if (status == cudaSuccess) {
        const Queue q{storage, storage + 1, storage + 2, storage + 2 + batch.nSb};
        init_queue<<<(batch.nSb + 127) / 128, 128, 0, stream>>>(batch, q);
        status = cudaGetLastError();
        if (status == cudaSuccess) {
            recon_queue<<<workers, RC_NT, 0, stream>>>(batch, params, q);
            status = cudaGetLastError();
        }
    }
    if (batch.bigScratch)
        cudaFreeAsync(batch.bigScratch, stream);
    cudaFreeAsync(storage, stream);
    if (status == cudaSuccess)
        bytes = qbytes + scratch_bytes;
    return status;
}
