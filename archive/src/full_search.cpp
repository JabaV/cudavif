#include "search.h"
#include "cuda_buffer.h"
#include "entropy_dev.h"
#include "pipeline.h"
#include "pinned.h"
#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>

namespace archive_av1 {
namespace {
// A library caller can destroy its CUDA context or its host thread between
// requests. Keep pinned DMA destinations within this encode's lifetime.
struct PinnedScope {
    explicit PinnedScope(cudaStream_t s) : stream(s), previous(gp_pinned_override()) {
        gp_pinned_override() = &stage;
    }
    ~PinnedScope() {
        gp_pinned_override() = previous;
        cudaStreamSynchronize(stream);
        if (stage.p)
            cudaFreeHost(stage.p);
        for (auto *p : stage.retired)
            cudaFreeHost(p);
        stage.p = nullptr;
        stage.retired.clear();
    }
    cudaStream_t stream;
    GpPinnedStage *previous;
    GpPinnedStage stage;
};
}
void full_search(const std::vector<Job> &jobs, const Options &o, bool alternate, std::vector<Decisions> &out,
                 Timing &t, GpTilePool *pool) {
    // Upstream's device constant tables are shared by encoder instances.
    static std::mutex lock;
    std::lock_guard<std::mutex> guard(lock);
    std::optional<Stream> local_stream;
    if (!pool)
        local_stream.emplace();
    cudaStream_t st = pool ? pool->stream() : static_cast<cudaStream_t>(*local_stream);
    PinnedScope staging(st);
    GpConfig c;
    const bool guide12 = jobs.front().image->depth == 12;
    c.wantRecon = o.verify_reconstruction && !guide12;
    c.depth = guide12 ? 10 : jobs.front().image->depth;
    if (guide12)
        c.palette = 0;
    c.yuv444 = std::any_of(jobs.begin(), jobs.end(), [](const Job &job) {
        return !job.alpha && job.image->yuvFormat == AVIF_PIXEL_FORMAT_YUV444;
    });
    c.lossless = o.qindex == 0;
    c.qindex = std::max(o.qindex, 1);
    c.llTileArea = 0;
    c.P.txSizeSearch = 1;
    c.P.txAllCL = 1;
    c.P.K = 6;
    c.P.Krecheck = 6;
    c.P.lambdaMul = 0.65f;
    c.P.filterIntra = 1;
    c.fLf = 2;
    c.fCdef = 2;
    c.edgeFilter = 1;
    c.P.rdoq = !alternate;
    // With 4:4:4 the source-edge estimate covers only the first chroma TX
    // of large leaves and cannot see reconstructed luma for CfL.
    c.P.uvInDp = c.depth == 8 ? GP_CHROMA_COST_420 : GP_CHROMA_COST_ALL;
    c.P.uvOverheadBits = 0;
    c.P.uvK = 6;
    if (!jobs.front().alpha && !c.lossless) {
        c.tuneIq = 1;
        c.vb = 1;
        c.qm = -2;
        c.P.qmDist = 1;
        c.P.qmRnd = 1;
    }
    if (alternate) {
        c.edgeFilter = 0;
        c.vb = 0;
        c.tuneIq = 0;
        c.qm = -1;
        c.P.qmRnd = 0;
        c.P.qmDist = 0;
        if (c.lossless)
            c.palette = 2;
    }
    struct Upload {
        DeviceBuffer<uint8_t> device;
        std::vector<uint8_t> padded;
    };
    std::vector<std::unique_ptr<Upload>> planes;
    std::vector<GpFrameIn> input(jobs.size());
    for (size_t i = 0; i < jobs.size(); ++i) {
        auto &f = input[i];
        const auto &im = *jobs[i].image;
        const auto fp = frame_parameters(jobs[i], o.qindex);
        f.W = fp.width;
        f.H = fp.height;
        f.aw = (f.W + 63) & ~63;
        f.ah = (f.H + 63) & ~63;
        f.mono = fp.monochrome;
        f.yuv444 = fp.chroma_format == AV1G_CHROMA_444;
        f.bitDepth = c.depth;
        f.colorMatrix = jobs[i].alpha ? -2 : int(fp.matrix_coefficients);
        for (int p = 0; p < (f.mono ? 1 : 3); ++p) {
            int sub = p && !f.yuv444, w = (f.W + sub) >> sub, h = (f.H + sub) >> sub;
            int stride = f.aw >> sub, rows = f.ah >> sub, bytes = f.bitDepth == 8 ? 1 : 2;
            auto *source = jobs[i].alpha ? im.alphaPlane : im.yuvPlanes[p];
            size_t pitch = jobs[i].alpha ? im.alphaRowBytes : im.yuvRowBytes[p];
            planes.emplace_back(std::make_unique<Upload>());
            auto &plane = *planes.back();
            plane.padded.resize(size_t(stride) * rows * bytes);
            for (int y = 0; y < rows; ++y) {
                auto *dst = plane.padded.data() + size_t(y) * stride * bytes;
                auto *src = source + size_t(std::min(y, h - 1)) * pitch;
                if (guide12) {
                    for (int x = 0; x < w; ++x) {
                        uint16_t sample;
                        std::memcpy(&sample, src + 2 * x, 2);
                        const uint16_t proposal = std::min(1023, (sample + 2) >> 2);
                        std::memcpy(dst + 2 * x, &proposal, 2);
                    }
                } else
                    std::memcpy(dst, src, w * bytes);
                for (int x = w; x < stride; ++x)
                    std::memcpy(dst + x * bytes, dst + (w - 1) * bytes, bytes);
            }
            plane.device.allocate(plane.padded.size());
            plane.device.upload(plane.padded.data(), st);
            f.dsrc[p] = plane.device.ptr;
            f.spitch[p] = stride;
            t.device_bytes += plane.padded.size();
        }
    }
    GpEncoder encoder;
    std::string why;
    if (encoder.init(c, why))
        throw std::runtime_error(why);
    GpTimes gpu;
    std::vector<GpFrameOut> coded;
    struct EntropyBuffers {
        cudaStream_t stream;
        GpDevRecords records;
        GpEntScratch scratch;
        ~EntropyBuffers() {
            gp_dev_records_free(records, stream);
            gp_ent_scratch_free(scratch, stream);
        }
    } entropy{st, {}, {}};
    const bool device_entropy = !o.verify_reconstruction && !guide12 && (!c.lossless || o.output_pool_images);
    if (encoder.encode(input, coded, gpu, why, st, device_entropy ? &entropy.records : nullptr))
        throw std::runtime_error(why);
    if (gpu.dpRepaired)
        throw std::runtime_error("partition search produced an incomplete tree");
    t.analysis_ms = gpu.analysis;
    t.partition_ms = gpu.dp;
    t.recon_ms = gpu.recon + gpu.postfilter;
    t.download_ms = gpu.download;
    t.device_bytes += gpu.deviceBytes;
    for (size_t i = 0; i < coded.size(); ++i) {
        auto &d = out[i];
        auto &v = coded[i];
        const auto fmt = frame_parameters(jobs[i], o.qindex);
        d.fp = v.fp;
        d.fp.bit_depth = fmt.bit_depth;
        d.fp.version = fmt.version;
        d.fp.color_description = 1;
        d.fp.color_primaries = fmt.color_primaries;
        d.fp.transfer_characteristics = fmt.transfer_characteristics;
        d.fp.matrix_coefficients = fmt.matrix_coefficients;
        d.fp.limited_range = fmt.limited_range;
        d.fp.chroma_sample_position = fmt.chroma_sample_position;
        if (device_entropy) {
            entropy.records.fp[i] = d.fp;
            continue;
        }
        d.blocks = std::move(v.blocks);
        d.first_tx = std::move(v.block_txb);
        d.tx = std::move(v.txb);
        if (guide12) {
            d.refine_native12 = true;
            d.levels12.resize(v.coeffs.size());
            for (auto &block : d.blocks)
                block.skip = 0;
        } else
            d.levels = std::move(v.coeffs);
        d.palettes = std::move(v.palettes);
        d.color_map = std::move(v.color_map);
        for (int p = 0; p < 3; ++p)
            d.recon[p] = std::move(v.recon[p]);
    }
    if (device_entropy) {
        std::vector<std::vector<std::vector<uint8_t>>> tiles;
        const auto begin = Clock::now();
        if (gp_entropy_dev(entropy.records, st, entropy.scratch, tiles, nullptr, why, pool))
            throw std::runtime_error(why);
        t.entropy_batch_ms = milliseconds(begin);
        t.device_bytes += entropy.scratch.bytes + (pool ? pool->capacity() : 0);
        if (pool)
            return;
        for (size_t i = 0; i < out.size(); ++i)
            if (gp_assemble_obus(&out[i].fp, tiles[i], false, out[i].device_obu, why))
                throw std::runtime_error(why);
    }
}
} // namespace archive_av1
