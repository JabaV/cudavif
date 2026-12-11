// device-resident DecisionRecords of a batch (output of k_pack) and their GPU entropy coding
// through av1core's av1g_gpu::run_batch_device (entropy_dev.cu).
#ifndef GP_ENTROPY_DEV_H
#define GP_ENTROPY_DEV_H

#include <cuda_runtime.h>
#include <stdint.h>
#include <atomic>
#include <string>
#include <vector>
#include "av1g/decisions.h"

struct GpDevRecords {
    std::vector<av1g_frame_params> fp;   // per frame
    std::vector<uint32_t> blk0, txb0;    // [nFrames + 1] frame bases in blocks / txb
    std::vector<uint64_t> coef0;         // [nFrames + 1] frame bases in coeffs
    // device arrays (decode order, frames back to back), all inside `pool`
    av1g_block *blocks = nullptr;
    uint32_t *blockTxbRel = nullptr;     // frame-relative first txb of each block (no trailing entry)
    av1g_txb *txb = nullptr;             // coeff_off frame-relative
    int16_t *coeffs = nullptr;
    std::vector<uint32_t> pal0;          // [nFrames + 1] frame bases in palettes (empty: no palettes)
    std::vector<uint64_t> map0;          // [nFrames + 1] frame bases in colorMap
    av1g_palette *palettes = nullptr;    // block fields frame-relative; map_off relative to the frame's map0
    uint8_t *colorMap = nullptr;
    void *pool = nullptr;                // cudaMallocAsync'ed; free with gp_dev_records_free
    // trusted records (lossy batches, av1g_gpu::DevBatch): the closed loop's 4x4 mode-info and coefficient context maps
    // (in `maps`, its own allocation, freed with the records) and the tx blocks' symbol counts (k_pack, in `pool`)
    void *maps = nullptr;
    const uint8_t *miSize = nullptr, *yMode = nullptr, *skip = nullptr, *txSize = nullptr, *ctxLvl = nullptr, *ctxDc = nullptr;
    std::vector<uint64_t> ctx0;          // [3 * nFrames]: frame f's Y, U, V maps in ctxLvl / ctxDc
    uint32_t *itemCount = nullptr;
};
// GP_CHECK_TRUSTED=1: every device entropy batch also derives the maps, eob / tx types and counts and compares them with
// the trusted ones; the batches checked and the differences found
extern std::atomic<uint64_t> gp_trusted_checked, gp_trusted_diffs;

// per-thread / per-stream scratch for run_batch_device (grows on demand, reused across calls)
struct GpEntScratch {
    void *p = nullptr;
    size_t bytes = 0;
    uint64_t symbolHint = 0;             // 0 = av1core default capacity
};

struct GpPoolSlice {
    size_t source, destination, size;
    bool from_tiles;
};

struct GpPoolTransfer {
    cudaStream_t stream;
    cudaEvent_t packed, downloaded;
};

// Append complete tile payloads to one stream-owned device allocation. Frame
// ends index tile offsets, and tile offsets index the concatenated byte buffer.
class GpTilePool {
public:
    explicit GpTilePool(cudaStream_t stream) : stream_(stream) {}
    ~GpTilePool();
    GpTilePool(const GpTilePool &) = delete;
    GpTilePool &operator=(const GpTilePool &) = delete;

    cudaStream_t stream() const { return stream_; }
    size_t bytes() const { return size_; }
    size_t frames() const { return frame_ends_.size(); }
    size_t capacity() const { return capacity_; }
    cudaError_t append(const uint8_t *device_bytes, const uint64_t *tile_offsets,
                       const std::vector<uint32_t> &frame_tiles);
    cudaError_t pack_and_download(const std::vector<uint8_t> &prefixes, const std::vector<GpPoolSlice> &slices,
                                  uint8_t *bytes, size_t packed_size, const GpPoolTransfer *transfer);
    const std::vector<uint64_t> &tile_offsets() const { return tile_offsets_; }
    const std::vector<size_t> &frame_ends() const { return frame_ends_; }
    void clear();

private:
    cudaStream_t stream_;
    uint8_t *data_ = nullptr;
    size_t size_ = 0, capacity_ = 0;
    std::vector<uint64_t> tile_offsets_{0};
    std::vector<size_t> frame_ends_;
};

// Encode all frames. The status and tile spans are read once per entropy batch.
// With pool=NULL, also download the resulting tile payloads immediately.
int gp_entropy_dev(const GpDevRecords &R, cudaStream_t st, GpEntScratch &scr,
                   std::vector<std::vector<std::vector<uint8_t>>> &tileBytes, double *gpuMs, std::string &err,
                   GpTilePool *pool = nullptr);
void gp_dev_records_free(GpDevRecords &R, cudaStream_t st);
void gp_ent_scratch_free(GpEntScratch &s, cudaStream_t st);

#endif
