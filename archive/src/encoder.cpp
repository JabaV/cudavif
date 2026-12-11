#include "search.h"
#include "encode_stream.h"
#include "cuda_buffer.h"
#ifdef ARCHIVE_FULL_SEARCH
#include "entropy_dev.h"
#include "pipeline.h"
#endif
#include <algorithm>
#include <atomic>
#include <future>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <sstream>

extern "C" avifResult avifArchiveWrite(const avifImage *, avifROData, avifROData, avifRWData *);
#ifdef ARCHIVE_FULL_SEARCH
extern "C" avifResult avifArchiveWritePrefix(const avifImage *, avifROData, size_t, avifROData, avifRWData *);
#endif

namespace archive_av1 {
av1g_frame_params frame_parameters(const Job &job, int q) {
    const avifImage &im = *job.image;
    av1g_frame_params fp{};
    fp.version = AV1G_DECISIONS_VERSION;
    fp.width = im.width;
    fp.height = im.height;
    fp.base_q_idx = q;
    fp.monochrome = job.alpha || im.yuvFormat == AVIF_PIXEL_FORMAT_YUV400;
    fp.chroma_format =
        !fp.monochrome && im.yuvFormat == AVIF_PIXEL_FORMAT_YUV444 ? AV1G_CHROMA_444 : AV1G_CHROMA_420;
    fp.bit_depth = im.depth;
    fp.tile_cols_log2 = fp.tile_rows_log2 = -1;
    fp.color_description = 1;
    fp.color_primaries = job.alpha ? 2 : im.colorPrimaries;
    fp.transfer_characteristics = job.alpha ? 2 : im.transferCharacteristics;
    fp.matrix_coefficients = job.alpha ? 2 : im.matrixCoefficients;
    fp.limited_range = !job.alpha && im.yuvRange == AVIF_RANGE_LIMITED;
    fp.chroma_sample_position = job.alpha ? 0 : im.yuvChromaSamplePosition;
    return fp;
}

av1g_decision_record Decisions::view() {
    av1g_decision_record rec{};
    rec.fp = fp;
    rec.blocks = blocks.data();
    rec.n_blocks = blocks.size();
    rec.n_txb = tx.size();
    rec.txb = tx.data();
    rec.block_txb = first_tx.data();
    rec.n_coeffs = fp.bit_depth == 12 ? levels12.size() : levels.size();
    rec.coeffs = levels.data();
    rec.coeffs12 = levels12.data();
    rec.n_palettes = palettes.size();
    rec.palettes = palettes.data();
    rec.n_color_map = color_map.size();
    rec.color_map = color_map.data();
    return rec;
}

namespace {
using Indexes = std::vector<size_t>;
constexpr uint64_t MiB = 1024 * 1024;
void validate(const avifImage *im, const Options &o) {
    if (!im || !im->width || !im->height || im->width > 65536 || im->height > 65536 ||
        uint64_t(im->width) * im->height > AVIF_DEFAULT_IMAGE_SIZE_LIMIT)
        throw std::invalid_argument("image exceeds the supported geometry");
    if (o.qindex < 0 || o.qindex > 255 || !o.max_batch || o.max_batch > 65535 || !o.writer_threads ||
        o.writer_threads > 64 || o.output_pool_images > 65535)
        throw std::invalid_argument("qindex, max_batch or writer_threads outside supported range");
    if (o.finalists < 1 || o.finalists > 2 || (o.finalists == 2 && o.search != Search::full))
        throw std::invalid_argument("two finalists require full search");
    if (im->depth != 8 && im->depth != 10 && im->depth != 12)
        throw std::invalid_argument("expected 8/10/12-bit input");
    if (im->yuvFormat != AVIF_PIXEL_FORMAT_YUV444 && im->yuvFormat != AVIF_PIXEL_FORMAT_YUV420 &&
        im->yuvFormat != AVIF_PIXEL_FORMAT_YUV400)
        throw std::invalid_argument("expected 444, 420 or 400");
    if (im->gainMap)
        throw std::invalid_argument("gain map encoding is unsupported");
    if (im->yuvRange != AVIF_RANGE_FULL && im->yuvRange != AVIF_RANGE_LIMITED)
        throw std::invalid_argument("invalid range");
    if (im->matrixCoefficients == AVIF_MATRIX_COEFFICIENTS_IDENTITY &&
        (im->yuvRange != AVIF_RANGE_FULL || im->yuvFormat != AVIF_PIXEL_FORMAT_YUV444))
        throw std::invalid_argument("identity matrix requires full-range 444");
    if ((unsigned)im->yuvChromaSamplePosition > 2 ||
        (im->yuvFormat != AVIF_PIXEL_FORMAT_YUV420 &&
         im->yuvChromaSamplePosition != AVIF_CHROMA_SAMPLE_POSITION_UNKNOWN))
        throw std::invalid_argument("invalid chroma sample position");
    if (im->colorPrimaries > 255 || im->transferCharacteristics > 255 || im->matrixCoefficients > 255)
        throw std::invalid_argument("CICP value exceeds sequence header field");
    for (int p = 0; p < 4; ++p) {
        if (p == 3 && !im->alphaPlane)
            continue;
        if ((p == 1 || p == 2) && im->yuvFormat == AVIF_PIXEL_FORMAT_YUV400)
            continue;
        int sub = (p == 1 || p == 2) && im->yuvFormat == AVIF_PIXEL_FORMAT_YUV420;
        unsigned w = (im->width + sub) >> sub, h = (im->height + sub) >> sub;
        auto *data = p == 3 ? im->alphaPlane : im->yuvPlanes[p];
        size_t stride = p == 3 ? im->alphaRowBytes : im->yuvRowBytes[p];
        if (!data || stride < w * (im->depth == 8 ? 1u : 2u))
            throw std::invalid_argument("missing or short plane");
        if (im->depth > 8)
            for (unsigned y = 0; y < h; ++y)
                for (unsigned x = 0; x < w; ++x) {
                    uint16_t value;
                    std::memcpy(&value, data + y * stride + 2 * x, 2);
                    if (value >= (1u << im->depth))
                        throw std::invalid_argument("sample exceeds declared bit depth");
                }
    }
}

struct Memory {
    uint64_t host;
    uint64_t device;
};

Memory memory_budget(bool gpu, bool stream_ordered_allocations) {
    Memory budget{512 * MiB, UINT64_MAX};
    std::ifstream info("/proc/meminfo");
    std::string line;
    while (std::getline(info, line)) {
        if (line.rfind("MemAvailable:", 0) == 0) {
            std::istringstream value(line.substr(13));
            uint64_t kib;
            if (value >> kib)
                budget.host = kib * 1024 * 2 / 3;
            break;
        }
    }
    if (gpu) {
        size_t free = 0, total = 0;
        check(cudaMemGetInfo(&free, &total), "query free device memory");
        if (stream_ordered_allocations) {
            // CUDA can reuse the idle part of this process's current pool.
            // cudaMemGetInfo reports that backing memory as reserved.
            int device, reuse;
            cudaMemPool_t pool;
            uint64_t reserved, used;
            if (cudaGetDevice(&device) == cudaSuccess && cudaDeviceGetMemPool(&pool, device) == cudaSuccess &&
                cudaMemPoolGetAttribute(pool, cudaMemPoolReuseAllowOpportunistic, &reuse) == cudaSuccess && reuse &&
                cudaMemPoolGetAttribute(pool, cudaMemPoolAttrReservedMemCurrent, &reserved) == cudaSuccess &&
                cudaMemPoolGetAttribute(pool, cudaMemPoolAttrUsedMemCurrent, &used) == cudaSuccess && reserved > used)
                free += std::min<uint64_t>(reserved - used, total - free);
        }
        budget.device = free * 3 / 4;
    }
    return budget;
}

Memory estimate(const avifImage &im, const Options &o) {
    const uint64_t pixels = uint64_t((im.width + 63) & ~63u) * ((im.height + 63) & ~63u);
    const bool lossless = o.qindex == 0 || im.alphaPlane;
    const bool full = o.search == Search::full;
    // Host allowance covers padding, pinned downloads, packed decisions and
    // writer output. The caller's source planes are already resident.
    const uint64_t host_per_pixel = (lossless ? 36 : 22) +
                                    (im.depth > 8 ? 12 : 0) +
                                    (o.verify_reconstruction || o.finalists > 1 ? 12 : 0);
    // Device allowance includes simultaneous unpacked/packed decisions, shape
    // grids, wavefront scratch and lossless coefficient search. A frame's
    // actual allocation can vary with its content and neighbours in the batch.
    const uint64_t device_per_pixel = (full ? (lossless ? 112 : 64) : 56) +
                                      (im.depth > 8 ? 16 : 0);
    return {MiB / 4 + pixels * host_per_pixel, MiB + pixels * device_per_pixel};
}
struct Output {
    av1g_output v{};
    ~Output() { av1g_output_free(&v); }
};
struct Container {
    avifRWData bytes{};
    ~Container() { avifRWDataFree(&bytes); }
};
struct DeviceSelection {
    int previous = -1;
    DeviceSelection(bool enabled, int device) {
        if (!enabled)
            return;
        int current;
        check(cudaGetDevice(&current), "query current device");
        if (current != device) {
            check(cudaSetDevice(device), "select device");
            previous = current;
        }
    }
    ~DeviceSelection() {
        if (previous >= 0)
            cudaSetDevice(previous);
    }
};
void write_sample(Decisions &d, const Job &job, bool verify, Result &r) {
    auto start = Clock::now();
    if (!d.device_obu.empty()) {
        r.obu[job.alpha] = std::move(d.device_obu);
        r.timing.writer_ms += milliseconds(start);
        return;
    }
    Output out;
    auto rec = d.view();
    const bool lossless = !d.fp.base_q_idx;
    av1g_encode_opts opts{verify || lossless ? 0u : AV1G_ENC_NO_RECON, -1};
#ifdef ARCHIVE_FULL_SEARCH
    if (d.refine_native12)
        refine12(d, job, verify, out.v);
    else
#endif
        if (av1g_encode(&rec, &opts, &out.v) != AV1G_OK)
        throw std::runtime_error(out.v.error);
    if (verify || lossless)
        for (int p = 0; p < (d.fp.monochrome ? 1 : 3); ++p) {
            const size_t pitch = size_t(out.v.recon_w[p]) * (d.fp.bit_depth == 8 ? 1 : 2);
            const size_t n = pitch * out.v.recon_h[p];
            if (!out.v.recon[p])
                throw std::runtime_error("writer reconstruction missing");
            if (lossless) {
                const auto *src = job.alpha ? job.image->alphaPlane : job.image->yuvPlanes[p];
                const size_t stride = job.alpha ? job.image->alphaRowBytes : job.image->yuvRowBytes[p];
                for (int y = 0; y < out.v.recon_h[p]; ++y)
                    if (std::memcmp(src + size_t(y) * stride, out.v.recon[p] + y * pitch, pitch))
                        throw std::runtime_error("lossless reconstruction differs from source in plane " +
                                                 std::to_string(job.alpha ? 3 : p));
            }
            if (!verify)
                continue;
            if (d.recon[p].size() != n || std::memcmp(out.v.recon[p], d.recon[p].data(), n))
                throw std::runtime_error("search and writer reconstructions disagree in plane " +
                                         std::to_string(p));
            r.reconstruction[job.alpha ? 3 : p] = std::move(d.recon[p]);
        }
    r.obu[job.alpha].assign(out.v.obu, out.v.obu + out.v.obu_size);
    r.timing.writer_ms += milliseconds(start);
}
struct PendingTiles {
#ifdef ARCHIVE_FULL_SEARCH
    struct Download final : PackedAvif {
        uint8_t *pinned = nullptr;
        size_t capacity = 0;
        cudaEvent_t packed = nullptr, downloaded = nullptr;
        mutable std::atomic<cudaError_t> status{cudaSuccess};
        std::vector<uint8_t> pageable;
        std::vector<uint8_t> prefixes;
        std::vector<GpPoolSlice> slices;

        ~Download() override {
            wait();
            if (downloaded)
                cudaEventDestroy(downloaded);
            if (packed)
                cudaEventDestroy(packed);
            if (pinned)
                cudaFreeHost(pinned);
        }

        cudaError_t wait() const {
            auto value = status.load(std::memory_order_acquire);
            if (value == cudaErrorNotReady) {
                value = cudaEventSynchronize(downloaded);
                status.store(value, std::memory_order_release);
            }
            return value;
        }

        const uint8_t *data() const override {
            check(wait(), "finish AVIF output transfer");
            return pinned ? pinned : pageable.data();
        }

        bool reserve_pinned(size_t bytes) {
            check(wait(), "finish earlier AVIF output transfer");
            if (!packed)
                check(cudaEventCreateWithFlags(&packed, cudaEventDisableTiming), "create AVIF packing event");
            if (!downloaded)
                check(cudaEventCreateWithFlags(&downloaded, cudaEventDisableTiming | cudaEventBlockingSync),
                      "create AVIF transfer event");
            if (capacity >= bytes)
                return true;
            uint8_t *next = nullptr;
            const size_t rounded = (bytes + MiB - 1) / MiB * MiB;
            if (cudaHostAlloc(&next, rounded, cudaHostAllocDefault) != cudaSuccess) {
                cudaGetLastError();
                return false;
            }
            if (pinned)
                cudaFreeHost(pinned);
            pinned = next;
            capacity = rounded;
            return true;
        }
    };

    struct Item {
        av1g_frame_params frame;
        const avifImage *image;
        StreamResult *result;
    };
    Stream stream, output_stream;
    GpTilePool tiles{stream};
    // The writer can retain one download while the encoder fills the other.
    std::array<std::shared_ptr<Download>, 2> output_buffers;
    std::vector<Item> items;
    unsigned limit;
    bool return_obu;
    uint64_t byte_threshold;

    explicit PendingTiles(const Options &options)
        : limit(options.output_pool_images), return_obu(options.return_obu),
          byte_threshold(options.output_pool_byte_threshold) {}

    struct Output {
        StreamResult *result;
        size_t first, obu_start, end;
    };
    std::vector<Output> files;
    std::vector<uint8_t> prefixes;
    std::vector<GpPoolSlice> slices;
    size_t first_tile = 0, next_frame = 0, packed_size = 0;

    void prepare() {
        const auto &offsets = tiles.tile_offsets();
        const auto &frame_ends = tiles.frame_ends();
        for (auto &item : items) {
            auto &result = *item.result;
            const size_t begin = first_tile;
            const size_t end = frame_ends[next_frame++];
            first_tile = end;
            if (!result.error.empty())
                continue;

            const auto start = Clock::now();
            std::vector<uint8_t> header;
            unsigned tile_size_bytes;
            if (gp_obu_header(&item.frame, offsets.data() + begin, end - begin, false, header,
                              tile_size_bytes, result.error))
                continue;
            const size_t tail_size = offsets[end] - offsets[begin] + (end - begin - 1) * tile_size_bytes;
            const avifROData color{header.data(), header.size()}, alpha{result.obu[1].data(), result.obu[1].size()};
            Container prefix;
            const auto status = avifArchiveWritePrefix(item.image, color, tail_size, alpha, &prefix.bytes);
            if (status != AVIF_RESULT_OK) {
                result.error = avifResultToString(status);
                continue;
            }

            const size_t file_start = packed_size;
            const size_t obu_start = file_start + prefix.bytes.size - header.size();
            slices.push_back({prefixes.size(), packed_size, prefix.bytes.size, false});
            prefixes.insert(prefixes.end(), prefix.bytes.data, prefix.bytes.data + prefix.bytes.size);
            packed_size += prefix.bytes.size;
            for (size_t tile = begin; tile < end; ++tile) {
                const auto length = offsets[tile + 1] - offsets[tile];
                if (tile + 1 < end) {
                    slices.push_back({prefixes.size(), packed_size, tile_size_bytes, false});
                    for (unsigned k = 0; k < tile_size_bytes; ++k)
                        prefixes.push_back(uint8_t((length - 1) >> (8 * k)));
                    packed_size += tile_size_bytes;
                }
                slices.push_back({size_t(offsets[tile]), packed_size, size_t(length), true});
                packed_size += length;
            }
            result.timing.mux_ms = milliseconds(start);
            files.push_back({&result, file_start, obu_start, packed_size});
        }
        items.clear();
    }

    bool ready() const {
        return tiles.frames() >= limit ||
               (byte_threshold && std::max(packed_size, tiles.bytes()) >= byte_threshold);
    }

    void flush() {
        if (files.empty()) {
            clear();
            return;
        }
        std::shared_ptr<Download> bytes;
        for (auto &buffer : output_buffers) {
            if (!buffer)
                buffer = std::make_shared<Download>();
            if (buffer.use_count() == 1 && buffer->reserve_pinned(packed_size)) {
                bytes = buffer;
                break;
            }
        }
        if (bytes) {
            prefixes.swap(bytes->prefixes);
            slices.swap(bytes->slices);
            const GpPoolTransfer transfer{output_stream, bytes->packed, bytes->downloaded};
            check(tiles.pack_and_download(bytes->prefixes, bytes->slices, bytes->pinned, packed_size, &transfer),
                  "queue packed AVIF output transfer");
            bytes->status.store(cudaErrorNotReady, std::memory_order_release);
        } else {
            // A library consumer may retain more groups than the disk writer.
            bytes = std::make_shared<Download>();
            bytes->pageable.resize(packed_size);
            check(tiles.pack_and_download(prefixes, slices, bytes->pageable.data(), packed_size, nullptr),
                  "download packed AVIF output pool");
        }
        for (auto file : files) {
            auto &result = *file.result;
            result.packed = bytes;
            result.file_start = file.first;
            result.file_end = file.end;
            result.color_start = return_obu ? file.obu_start : file.end;
            if (!return_obu)
                result.obu = {};
            result.timing.output_pool_images = files.size();
            result.timing.output_pool_bytes = packed_size;
            const auto prefix_bytes = bytes->pinned ? bytes->prefixes.size() + bytes->slices.size() * sizeof(GpPoolSlice)
                                                    : prefixes.size() + slices.size() * sizeof(GpPoolSlice);
            result.timing.device_bytes = std::max<uint64_t>(result.timing.device_bytes,
                tiles.capacity() + packed_size + prefix_bytes);
        }
        clear();
    }

    void fail(const char *message) {
        const auto fail_result = [&](StreamResult &r) {
            if (r.error.empty() && !r.has_file()) {
                r.obu = {};
                r.error = message;
            }
        };
        for (auto &file : files)
            fail_result(*file.result);
        for (auto &item : items)
            fail_result(*item.result);
        clear();
    }

    void clear() {
        tiles.clear();
        items.clear();
        files.clear();
        prefixes.clear();
        slices.clear();
        first_tile = next_frame = packed_size = 0;
    }
#endif
};

void process(const std::vector<const avifImage *> &images, const Indexes &idx, bool alpha, Options o,
             std::vector<StreamResult> &results, bool alternate = false, PendingTiles *pending = nullptr) {
    if (idx.empty())
        return;
    if (alpha)
        o.qindex = 0;
    try {
        std::vector<Job> jobs;
        for (auto i : idx)
            jobs.push_back({images[i], alpha});
        std::vector<Decisions> decisions(jobs.size());
        Timing t;
        auto start = Clock::now();
        const bool wide = jobs.front().image->depth == 12;
#ifdef ARCHIVE_FULL_SEARCH
        const bool defer = pending && !alternate && !alpha && !wide &&
                           !o.verify_reconstruction && o.search == Search::full;
        if (defer)
            pending->items.reserve(pending->items.size() + idx.size());
#endif
#ifndef ARCHIVE_FULL_SEARCH
        if (wide && alternate)
            o.search = Search::fixed8_cuda;
#endif
#ifdef ARCHIVE_FULL_SEARCH
        if (o.search == Search::full && (!wide || !alternate))
            full_search(jobs, o, alternate, decisions, t, defer ? &pending->tiles : nullptr);
#else
        if (o.search == Search::full && !wide)
            throw std::runtime_error("full search was disabled at build time");
#endif
        else
            fixed_search(jobs, o, decisions, t);
        t.search_ms = milliseconds(start);
        std::atomic<size_t> cursor{0};
        auto emit = [&]() {
            for (size_t k = cursor.fetch_add(1); k < idx.size(); k = cursor.fetch_add(1)) {
                auto &r = results[idx[k]];
                if (!alpha && !alternate)
                    r.timing.search_batch_images = idx.size();
                r.timing.search_ms += t.search_ms;
                r.timing.analysis_ms += t.analysis_ms;
                r.timing.partition_ms += t.partition_ms;
                r.timing.recon_ms += t.recon_ms;
                r.timing.download_ms += t.download_ms;
                r.timing.entropy_batch_ms += t.entropy_batch_ms;
                r.timing.device_bytes = std::max(r.timing.device_bytes, t.device_bytes);
#ifdef ARCHIVE_FULL_SEARCH
                if (defer) {
                    pending->items.push_back({decisions[k].fp, jobs[k].image, &r});
                    continue;
                }
#endif
                try {
                    write_sample(decisions[k], jobs[k], o.verify_reconstruction, r);
                } catch (const std::exception &e) {
                    r.error = e.what();
                }
            }
        };
#ifdef ARCHIVE_FULL_SEARCH
        if (defer) {
            emit();
            return;
        }
#endif
        std::vector<std::future<void>> writers;
        for (unsigned n = 1; n < std::min<size_t>(o.writer_threads, idx.size()); ++n)
            writers.push_back(std::async(std::launch::async, emit));
        emit();
        for (auto &writer : writers)
            writer.get();
    } catch (const std::exception &e) {
        if (idx.size() == 1) {
            results[idx.front()].error = e.what();
            return;
        }
        const auto mid = idx.begin() + idx.size() / 2;
        process(images, Indexes(idx.begin(), mid), alpha, o, results, alternate, pending);
        process(images, Indexes(mid, idx.end()), alpha, o, results, alternate, pending);
    }
}
uint64_t squared_error(const avifImage &im, int p, const std::vector<uint8_t> &recon) {
    const uint8_t *src = p == 3 ? im.alphaPlane : im.yuvPlanes[p];
    const size_t pitch = p == 3 ? im.alphaRowBytes : im.yuvRowBytes[p];
    const int sub = (p == 1 || p == 2) && im.yuvFormat == AVIF_PIXEL_FORMAT_YUV420;
    const unsigned w = (im.width + sub) >> sub, h = (im.height + sub) >> sub;
    uint64_t sum = 0;
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            size_t i = size_t(y) * w + x;
            int delta;
            if (im.depth == 8)
                delta = int(src[y * pitch + x]) - recon[i];
            else {
                uint16_t source, value;
                std::memcpy(&source, src + y * pitch + 2 * x, 2);
                std::memcpy(&value, recon.data() + 2 * i, 2);
                delta = int(source) - int(value);
            }
            sum += uint64_t(delta * delta);
        }
    return sum;
}
void choose(const std::vector<const avifImage *> &images, const Indexes &indices, bool alpha, Options o,
            std::vector<StreamResult> &results, PendingTiles *pending = nullptr) {
    if (indices.empty())
        return;
    const bool compare = o.finalists == 2;
    bool keep_recon = o.verify_reconstruction;
    if (compare)
        o.verify_reconstruction = true;
    process(images, indices, alpha, o, results, false, pending);
    if (!compare)
        return;
    std::vector<const avifImage *> subset;
    for (auto i : indices)
        subset.push_back(images[i]);
    Indexes local(subset.size());
    std::iota(local.begin(), local.end(), 0);
    std::vector<StreamResult> alternatives(local.size());
    process(subset, local, alpha, o, alternatives, true);
    for (size_t j = 0; j < indices.size(); ++j) {
        const avifImage &im = *subset[j];
        auto &a = results[indices[j]], &b = alternatives[j];
        if (!a.error.empty())
            continue;
        if (!b.error.empty()) {
            a.error = b.error;
            continue;
        }
        bool take = b.obu[alpha].size() < a.obu[alpha].size();
        int first = alpha ? 3 : 0, end = alpha ? 4 : im.yuvFormat == AVIF_PIXEL_FORMAT_YUV400 ? 1 : 3;
        if (take && !alpha && o.qindex) {
            for (int p = first; p < end && take; ++p)
                take = squared_error(im, p, b.reconstruction[p]) <= squared_error(im, p, a.reconstruction[p]);
        }
        if (take) {
            a.obu[alpha] = std::move(b.obu[alpha]);
            a.alternate_mask |= 1u << alpha;
        }
        for (int p = first; p < end; ++p) {
            if (!keep_recon)
                a.reconstruction[p].clear();
            else if (take)
                a.reconstruction[p] = std::move(b.reconstruction[p]);
        }
        a.timing.search_ms += b.timing.search_ms;
        a.timing.analysis_ms += b.timing.analysis_ms;
        a.timing.partition_ms += b.timing.partition_ms;
        a.timing.recon_ms += b.timing.recon_ms;
        a.timing.download_ms += b.timing.download_ms;
        a.timing.entropy_batch_ms += b.timing.entropy_batch_ms;
        a.timing.writer_ms += b.timing.writer_ms;
        a.timing.device_bytes = std::max(a.timing.device_bytes, b.timing.device_bytes);
    }
}

void encode_group(const std::vector<const avifImage *> &images, const Options &o, PendingTiles *pending,
                  std::vector<StreamResult> &results) {
    std::map<unsigned, Indexes> depths;
    for (size_t i = 0; i < images.size(); ++i) {
        try {
            validate(images[i], o);
            depths[images[i]->depth].push_back(i);
        } catch (const std::exception &e) {
            results[i].error = e.what();
        }
    }
    if (depths.empty())
        return;
    try {
        const bool gpu = o.search != Search::fixed8_reference;
        auto mux_result = [&](size_t i) {
            auto &r = results[i];
            if (!r.error.empty()) {
                r.obu = {};
                r.reconstruction = {};
                return;
            }
            if (r.has_file())
                return;
            auto start = Clock::now();
            if (r.obu[0].empty())
                throw std::logic_error("missing color OBU");
            Container mux;
            avifROData color{r.obu[0].data(), r.obu[0].size()}, alpha{r.obu[1].data(), r.obu[1].size()};
            auto status = avifArchiveWrite(images[i], color, alpha, &mux.bytes);
            if (status == AVIF_RESULT_OK)
                r.avif.assign(mux.bytes.data, mux.bytes.data + mux.bytes.size);
            else
                r.error = avifResultToString(status);
            if (!o.return_obu || status != AVIF_RESULT_OK)
                r.obu = {};
            r.timing.mux_ms = milliseconds(start);
        };
        for (auto &[depth, indices] : depths) {
            for (size_t first = 0; first < indices.size();) {
                auto budget = memory_budget(gpu, o.search == Search::full);
                size_t end = first;
                Memory used{};
                while (end < indices.size() && end - first < o.max_batch) {
                    const auto next = estimate(*images[indices[end]], o);
                    if (used.host + next.host > budget.host || used.device + next.device > budget.device)
                        break;
                    used.host += next.host;
                    used.device += next.device;
                    ++end;
                }
                if (end == first) {
                    results[indices[first++]].error = "image exceeds available scratch memory budget";
                    continue;
                }
                Indexes group(indices.begin() + first, indices.begin() + end), alphas;
                choose(images, group, false, o, results, pending);
                for (auto i : group)
                    if (images[i]->alphaPlane && results[i].error.empty())
                        alphas.push_back(i);
                choose(images, alphas, true, o, results);
#ifdef ARCHIVE_FULL_SEARCH
                if (pending) {
                    pending->prepare();
                    if (pending->ready())
                        pending->flush();
                }
#endif
                if (!pending || depth == 12)
                    for (size_t i : group)
                        mux_result(i);
                first = end;
            }
        }
    } catch (const std::exception &e) {
#ifdef ARCHIVE_FULL_SEARCH
        if (pending)
            pending->fail(e.what());
#endif
        for (auto &r : results)
            if (!r.has_file() && r.error.empty())
                r.error = e.what();
    }
}
} // namespace

void encode_stream(const Options &o, const std::function<bool(std::vector<const avifImage *> &)> &load,
                   const std::function<void(ResultGroups &&)> &emit) {
    std::deque<std::vector<StreamResult>> groups;
    std::vector<const avifImage *> images;
    std::optional<DeviceSelection> selected;
    std::unique_ptr<PendingTiles> pending;
    std::string device_error;
    auto drain = [&] {
        ResultGroups ready;
        while (!groups.empty()) {
            auto &group = groups.front();
            if (std::any_of(group.begin(), group.end(), [](const StreamResult &r) { return !r.has_file() && r.error.empty(); }))
                break;
            ready.push_back(std::move(group));
            groups.pop_front();
        }
        if (!ready.empty())
            emit(std::move(ready));
    };
    while (load(images)) {
        auto &group = groups.emplace_back(images.size());
        if (!images.empty() && !selected && device_error.empty()) {
            try {
                selected.emplace(o.search != Search::fixed8_reference, o.device);
#ifdef ARCHIVE_FULL_SEARCH
                if (o.output_pool_images && o.output_pool_images <= 65535 && o.search == Search::full &&
                    o.finalists == 1 && !o.verify_reconstruction)
                    pending = std::make_unique<PendingTiles>(o);
#endif
            } catch (const std::exception &e) {
                device_error = e.what();
            }
        }
        if (device_error.empty())
            encode_group(images, o, pending.get(), group);
        else
            for (auto &result : group)
                result.error = device_error;
        drain();
    }
#ifdef ARCHIVE_FULL_SEARCH
    if (pending) {
        try {
            pending->flush();
        } catch (const std::exception &e) {
            pending->fail(e.what());
        }
    }
#endif
    drain();
    if (!groups.empty())
        throw std::logic_error("incomplete archive output group");
}

std::vector<Result> encode(const std::vector<const avifImage *> &images, const Options &o) {
    std::vector<Result> results;
    bool provided = false;
    encode_stream(o, [&](std::vector<const avifImage *> &input) {
        if (provided)
            return false;
        provided = true;
        input = images;
        return true;
    }, [&](ResultGroups &&ready) {
        auto &group = ready.front();
        results.reserve(group.size());
        for (auto &r : group) {
            if (r.packed) {
                try {
                    const auto file = r.file(), color = r.color();
                    r.avif.assign(file.data, file.data + file.size);
                    if (color.size)
                        r.obu[0].assign(color.data, color.data + color.size);
                } catch (const std::exception &e) {
                    r.error = e.what();
                    r.avif.clear();
                    r.obu = {};
                }
            }
            results.push_back(std::move(static_cast<Result &>(r)));
        }
    });
    return results;
}
} // namespace archive_av1
