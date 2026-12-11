// GPU entropy coding of DecisionRecords that are already on the GPU (output of k_pack),
// through av1core's device entry point av1g_gpu::run_batch_device (stream-ordered, no allocations or
// syncs inside, byte-identical to the CPU writer).  This file only manages the scratch buffer, the
// symbol-capacity retry and the download of the packed tile payloads.
#include "entropy_dev.h"
#include "pinned.h"
#include "av1g/gpu_entropy.h"

#include <cuda_runtime.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

// (the error is also cleared from the thread's last-error state: left there, a failed allocation made the next batch's
// cub size query in this thread fail, so its scratch came out too small: "scratch too small: N < M")
#define ECK(x)                                                                                     \
    do {                                                                                           \
        cudaError_t e_ = (x);                                                                      \
        if (e_ != cudaSuccess) {                                                                   \
            cudaGetLastError();                                                                    \
            err = std::string("CUDA: ") + cudaGetErrorString(e_) + " at " #x;                      \
            return -1;                                                                             \
        }                                                                                          \
    } while (0)

std::atomic<uint64_t> gp_trusted_checked{0}, gp_trusted_diffs{0};

// GP_CHECK_TRUSTED: the differences the device found (DevStatus::reserved)
static void note_trusted_check(const av1g_gpu::DevBatch &b, const av1g_gpu::DevStatus &st) {
    if (!b.checkTrusted) return;
    gp_trusted_checked++;
    gp_trusted_diffs += (uint64_t)st.reserved;
    if (st.reserved) fprintf(stderr, "[av1gpu] GP_CHECK_TRUSTED: %d differences between the trusted and the derived records\n", st.reserved);
}

GpTilePool::~GpTilePool() {
    if (data_)
        cudaFreeAsync(data_, stream_);
}

cudaError_t GpTilePool::append(const uint8_t *device_bytes, const uint64_t *tile_offsets,
                               const std::vector<uint32_t> &frame_tiles) {
    if (frame_tiles.empty())
        return cudaErrorInvalidValue;
    const size_t tiles = frame_tiles.back();
    if (tile_offsets[tiles] > std::numeric_limits<size_t>::max() - size_)
        return cudaErrorMemoryAllocation;
    const size_t bytes = static_cast<size_t>(tile_offsets[tiles]);
    const size_t required = size_ + bytes;
    tile_offsets_.reserve(tile_offsets_.size() + tiles);
    frame_ends_.reserve(frame_ends_.size() + frame_tiles.size() - 1);
    if (required > capacity_) {
        const size_t next_capacity = std::max(required, capacity_ + capacity_ / 2);
        uint8_t *next = nullptr;
        auto status = cudaMallocAsync(&next, next_capacity, stream_);
        if (status != cudaSuccess)
            return status;
        if (size_) {
            status = cudaMemcpyAsync(next, data_, size_, cudaMemcpyDeviceToDevice, stream_);
            if (status != cudaSuccess) {
                cudaFreeAsync(next, stream_);
                return status;
            }
        }
        if (data_)
            cudaFreeAsync(data_, stream_);
        data_ = next;
        capacity_ = next_capacity;
    }
    if (bytes) {
        const auto status = cudaMemcpyAsync(data_ + size_, device_bytes, bytes, cudaMemcpyDeviceToDevice, stream_);
        if (status != cudaSuccess)
            return status;
    }
    const size_t previous_tiles = tile_offsets_.size() - 1;
    for (size_t f = 1; f < frame_tiles.size(); ++f)
        frame_ends_.push_back(previous_tiles + frame_tiles[f]);
    for (size_t t = 1; t <= tiles; ++t)
        tile_offsets_.push_back(size_ + tile_offsets[t]);
    size_ = required;
    return cudaSuccess;
}

__global__ void pack_output(const uint8_t *tiles, const uint8_t *prefixes, const GpPoolSlice *slices,
                            uint8_t *packed) {
    const auto slice = slices[blockIdx.x];
    const auto *source = (slice.from_tiles ? tiles : prefixes) + slice.source;
    auto *dest = packed + slice.destination;
    for (size_t i = threadIdx.x; i < slice.size; i += blockDim.x)
        dest[i] = source[i];
}

cudaError_t GpTilePool::pack_and_download(const std::vector<uint8_t> &prefixes,
                                         const std::vector<GpPoolSlice> &slices, uint8_t *bytes,
                                         size_t packed_size, const GpPoolTransfer *transfer) {
    if (!packed_size)
        return cudaSuccess;
    struct Scratch {
        cudaStream_t stream;
        void *packed = nullptr, *prefixes = nullptr, *slices = nullptr;
        ~Scratch() {
            if (slices) cudaFreeAsync(slices, stream);
            if (prefixes) cudaFreeAsync(prefixes, stream);
            if (packed) cudaFreeAsync(packed, stream);
        }
    } scratch{stream_};
    auto status = cudaMallocAsync(&scratch.packed, packed_size, stream_);
    if (status != cudaSuccess)
        return status;
    status = cudaMallocAsync(&scratch.prefixes, prefixes.size(), stream_);
    if (status != cudaSuccess)
        return status;
    const size_t slice_bytes = slices.size() * sizeof(GpPoolSlice);
    status = cudaMallocAsync(&scratch.slices, slice_bytes, stream_);
    if (status != cudaSuccess)
        return status;
    status = cudaMemcpyAsync(scratch.prefixes, prefixes.data(), prefixes.size(), cudaMemcpyHostToDevice, stream_);
    if (status == cudaSuccess)
        status = cudaMemcpyAsync(scratch.slices, slices.data(), slice_bytes, cudaMemcpyHostToDevice, stream_);
    if (status == cudaSuccess) {
        pack_output<<<slices.size(), 256, 0, stream_>>>(data_, static_cast<const uint8_t *>(scratch.prefixes),
                                                       static_cast<const GpPoolSlice *>(scratch.slices),
                                                       static_cast<uint8_t *>(scratch.packed));
        status = cudaGetLastError();
    }
    if (status != cudaSuccess) {
        cudaStreamSynchronize(stream_);
        return status;
    }
    if (!transfer) {
        status = cudaMemcpyAsync(bytes, scratch.packed, packed_size, cudaMemcpyDeviceToHost, stream_);
        const auto complete = cudaStreamSynchronize(stream_);
        return status == cudaSuccess ? complete : status;
    }
    status = cudaEventRecord(transfer->packed, stream_);
    if (status == cudaSuccess)
        status = cudaStreamWaitEvent(transfer->stream, transfer->packed, 0);
    if (status == cudaSuccess)
        status = cudaMemcpyAsync(bytes, scratch.packed, packed_size, cudaMemcpyDeviceToHost, transfer->stream);
    if (status == cudaSuccess)
        status = cudaEventRecord(transfer->downloaded, transfer->stream);
    if (status == cudaSuccess)
        status = cudaFreeAsync(scratch.packed, transfer->stream);
    if (status == cudaSuccess)
        scratch.packed = nullptr;
    else {
        cudaStreamSynchronize(stream_);
        cudaStreamSynchronize(transfer->stream);
    }
    return status;
}

void GpTilePool::clear() {
    size_ = 0;
    tile_offsets_.resize(1);
    frame_ends_.clear();
}

int gp_entropy_dev(const GpDevRecords &R, cudaStream_t st, GpEntScratch &scr,
                   std::vector<std::vector<std::vector<uint8_t>>> &tileBytes, double *gpuMs, std::string &err, GpTilePool *pool) {
    const uint32_t nF = (uint32_t)R.fp.size();
    std::vector<av1g_gpu::DevFrame> frames(nF);
    for (uint32_t f = 0; f < nF; f++) {
        frames[f].fp = R.fp[f];
        frames[f].blockBase = R.blk0[f];
        frames[f].nBlocks = R.blk0[f + 1] - R.blk0[f];
        frames[f].txbBase = R.txb0[f];
        frames[f].nTxb = R.txb0[f + 1] - R.txb0[f];
        frames[f].coeffBase = R.coef0[f];
        if (R.palettes && f + 1 < R.pal0.size()) {
            frames[f].palBase = R.pal0[f];
            frames[f].nPal = R.pal0[f + 1] - R.pal0[f];
            frames[f].mapBase = R.map0[f];
            frames[f].nMap = R.map0[f + 1] - R.map0[f];
        }
        if (R.ctxLvl)
            for (int p = 0; p < 3; p++) frames[f].ctxOff[p] = R.ctx0[3 * (size_t)f + p];
    }
    av1g_gpu::DevBatch b;
    b.frames = frames.data();
    b.nFrames = nF;
    b.blocks = R.blocks;
    b.blockTxb = R.blockTxbRel;
    b.txb = R.txb;
    b.coeffs = R.coeffs;
    b.palettes = R.palettes;
    b.colorMap = R.colorMap;
    b.symbolCapacity = scr.symbolHint;
    static const bool useTrusted = !getenv("GP_TRUSTED") || atoi(getenv("GP_TRUSTED")) != 0;
    if (R.ctxLvl && useTrusted) {
        b.miSize = R.miSize; b.yMode = R.yMode; b.skip = R.skip; b.txSize = R.txSize;
        b.ctxLvl = R.ctxLvl; b.ctxDc = R.ctxDc;
        b.itemCount = R.itemCount;
        static const bool check = getenv("GP_CHECK_TRUSTED") && atoi(getenv("GP_CHECK_TRUSTED")) != 0;
        b.checkTrusted = check;
    }
    cudaEvent_t e0, e1;
    cudaEventCreate(&e0);
    cudaEventCreate(&e1);
    av1g_gpu::DevResult r;
    std::vector<uint8_t> res;
    for (int attempt = 0; attempt < 2; attempt++) {
        const size_t need = av1g_gpu::run_batch_device_scratch_bytes(b);
        if (need > scr.bytes) {
            if (scr.p) cudaFreeAsync(scr.p, st);
            scr.p = nullptr;
            scr.bytes = 0;
            ECK(cudaMallocAsync(&scr.p, need, st));
            scr.bytes = need;
        }
        cudaEventRecord(e0, st);
        if (av1g_gpu::run_batch_device(b, st, scr.p, need, r, err)) return -1;
        cudaEventRecord(e1, st);
        res.resize(r.resultBytes);
        {
            GpPinnedStage &PS = gp_pinned();
            if (PS.stage(res.data(), r.result, r.resultBytes, st) || PS.flush(st)) { err = "pinned download failed"; return -1; }
        }
        av1g_gpu::DevStatus status;
        memcpy(&status, res.data(), sizeof status);
        if (status.error == av1g_gpu::AV1G_GPU_ERR_SYMBOLS && attempt == 0) {
            b.symbolCapacity = status.symbols + status.symbols / 8;   // rerun with the exact need (+12 %)
            scr.symbolHint = std::max(scr.symbolHint, b.symbolCapacity);
            continue;
        }
        if (status.error) { err = "run_batch_device error " + std::to_string(status.error); return -1; }
        note_trusted_check(b, status);
        break;
    }
    float ms = 0;
    cudaEventElapsedTime(&ms, e0, e1);
    cudaEventDestroy(e0);
    cudaEventDestroy(e1);
    if (gpuMs) *gpuMs = ms;
    const uint64_t *off = (const uint64_t *)(res.data() + sizeof(av1g_gpu::DevStatus));
    if (pool) {
        tileBytes.clear();
        if (pool->stream() != st) {
            err = "entropy output pool belongs to a different CUDA stream";
            return -1;
        }
        ECK(pool->append(r.bytes, off, r.frameTile0));
        return 0;
    }
    std::vector<uint8_t> bytes(off[r.nTiles]);
    {
        GpPinnedStage &PS = gp_pinned();
        if (PS.stage(bytes.data(), r.bytes, bytes.size(), st) || PS.flush(st)) { err = "pinned download failed"; return -1; }
    }
    tileBytes.assign(nF, {});
    for (uint32_t f = 0; f < nF; f++)
        for (uint32_t t = r.frameTile0[f]; t < r.frameTile0[f + 1]; t++)
            tileBytes[f].emplace_back(bytes.begin() + off[t], bytes.begin() + off[t + 1]);
    return 0;
}

void gp_dev_records_free(GpDevRecords &R, cudaStream_t st) {
    if (R.pool) cudaFreeAsync(R.pool, st);
    if (R.maps) cudaFreeAsync(R.maps, st);
    R.pool = R.maps = nullptr;
    R.miSize = R.yMode = R.skip = R.txSize = R.ctxLvl = R.ctxDc = nullptr;
    R.itemCount = nullptr;
}

void gp_ent_scratch_free(GpEntScratch &s, cudaStream_t st) {
    if (s.p) cudaFreeAsync(s.p, st);
    s.p = nullptr;
    s.bytes = 0;
}
