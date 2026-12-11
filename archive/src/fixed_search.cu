#include "search.h"
#include "cuda_buffer.h"
#include "av1g/blockinfo.h"
#include "av1g/dsp.h"
#include <algorithm>
#include <cstring>
#include <memory>

namespace archive_av1 {
namespace {
// Q14 pseudoinverse of the AV1 1-D DCT basis (DC scale 1/sqrt(2)).
AV1G_TABLE(int16_t, Forward4, [16],
           {5793, 5793, 5793, 5793, 7568, 3135, -3135, -7568, 5793, -5793, -5793, 5793, 3135, -7568, 7568, -3135})
AV1G_TABLE(int16_t, Forward8, [64],
           {2896,  2896,  2896,  2896, 2896, 2896,  2896,  2896,  4017,  3406,  2276,  799,   -799,
            -2276, -3406, -4017, 3784, 1567, -1567, -3784, -3784, -1567, 1567,  3784,  3406,  -799,
            -4017, -2276, 2276,  4017, 799,  -3406, 2896,  -2896, -2896, 2896,  2896,  -2896, -2896,
            2896,  2276,  -4017, 799,  3406, -3406, -799,  4017,  -2276, 1567,  -3784, 3784,  -1567,
            -1567, 3784,  -3784, 1567, 799,  -2276, 3406,  -4017, 4017,  -3406, 2276,  -799})
struct Leaf {
    int32_t levels[64];
    uint8_t mode, tx_depth;
};
struct Plane {
    const uint16_t *src;
    uint16_t *rec;
    Leaf *leaves;
    int stride, side, candidates;
};
struct TileStart {
    int x, y;
};
struct Frame {
    Plane planes[3];
    const TileStart *tiles;
    int columns, rows, sb_cols, channels, dcq, acq;
};
struct Candidate {
    int32_t tmp[64], prediction[64], levels[64], pixels[64];
    uint64_t parts[32], cost;
    uint32_t errors[32];
};
struct Group {
    int lane, size;
    AV1G_HDI void sync() const {
#ifdef __CUDA_ARCH__
        __syncwarp();
#endif
    }
};
AV1G_HD int round_div(int64_t value, int64_t divisor) {
    return int(value < 0 ? -((-value + divisor / 2) / divisor) : (value + divisor / 2) / divisor);
}
AV1G_HD unsigned magnitude_bits(unsigned v) {
#ifdef __CUDA_ARCH__
    return 32 - __clz(v);
#else
    return 32 - AV1G_HOST_CLZ(v);
#endif
}
// Each warp owns one candidate and its scratch. The CPU oracle uses a group of size one.
template <int BD, int N>
AV1G_HDI void transform_block(Group g, Candidate &c, const Plane &p, int x, int y, TileStart tile, int dx, int dy,
                              int mode, int dcq, int acq, bool lossless, bool zero) {
    int off = dy * p.side + dx, stride = p.stride;
    const uint16_t *edges = lossless ? p.src : p.rec;
    bool top = y > tile.y * p.side, left = x > tile.x * p.side;
    // A split-transform candidate consumes its own completed internal edges.
    auto above = [&](int i) {
        return (!lossless && dy) ? c.pixels[(dy - 1) * p.side + dx + i] : int(edges[(y - 1) * stride + x + i]);
    };
    auto beside = [&](int i) {
        return (!lossless && dx) ? c.pixels[(dy + i) * p.side + dx - 1] : int(edges[(y + i) * stride + x - 1]);
    };
    int dc = 1 << (BD - 1);
    if (top || left) {
        int sum = 0, count = N * (int(top) + int(left));
        for (int i = 0; i < N; ++i) {
            if (top)
                sum += above(i);
            if (left)
                sum += beside(i);
        }
        dc = (sum + count / 2) / count;
    }
    // These predictors consume exactly N samples on each edge and the corner.
    // tmp is free until every prediction has been consumed by the forward transform.
    int32_t *upper = c.tmp + 1, *western = c.tmp + 11;
    if constexpr (BD == 12) {
        if (mode >= AV1G_SMOOTH_PRED) {
            for (int i = g.lane; i < N; i += g.size) {
                upper[i] = top ? above(i) : left ? beside(0) : (1 << (BD - 1)) - 1;
                western[i] = left ? beside(i) : top ? above(0) : (1 << (BD - 1)) + 1;
            }
            if (!g.lane) {
                const int corner = top && left ? ((!lossless && dx && dy) ? c.pixels[(dy - 1) * p.side + dx - 1]
                                                                          : edges[(y - 1) * stride + x - 1])
                                   : top       ? above(0)
                                   : left      ? beside(0)
                                               : 1 << (BD - 1);
                western[-1] = upper[-1] = corner;
            }
            g.sync();
        }
    }
    for (int i = g.lane; i < N * N; i += g.size) {
        int r = i / N, col = i % N, pos = off + r * p.side + col, pred = dc;
        if (mode == AV1G_V_PRED)
            pred = top ? above(col) : left ? beside(0) : (1 << (BD - 1)) - 1;
        if (mode == AV1G_H_PRED)
            pred = left ? beside(r) : top ? above(0) : (1 << (BD - 1)) + 1;
        if constexpr (BD == 12)
            if (mode >= AV1G_SMOOTH_PRED)
                pred = av1g_pred_pixel_up(mode, 0, r, col, N == 8 ? 3 : 2, N == 8 ? 3 : 2, upper, western, 0, 0);
        c.prediction[pos] = pred;
        c.pixels[pos] = int(p.src[(y + r) * stride + x + col]) - pred;
    }
    g.sync();
    if (lossless) {
        if (!g.lane) {
            int32_t residual[16], q[16];
            for (int i = 0; i < 16; ++i)
                residual[i] = c.pixels[off + (i / 4) * p.side + i % 4];
            av1g_fwht4x4(residual, q);
            for (int i = 0; i < 16; ++i)
                c.levels[off + (i / 4) * p.side + i % 4] = q[i];
        }
        g.sync();
    } else {
        const int16_t *matrix = N == 4 ? AV1G_T(Forward4) : AV1G_T(Forward8);
        const int shift = AV1G_T(Transform_Row_Shift)[N == 4 ? AV1G_TX_4X4 : AV1G_TX_8X8];
        for (int i = g.lane; i < N * N; i += g.size) {
            int k = i / N, col = i % N, sum = 0;
            for (int j = 0; j < N; ++j)
                sum += matrix[k * N + j] * c.pixels[off + j * p.side + col];
            c.tmp[i] = sum;
        }
        g.sync();
        for (int i = g.lane; i < N * N; i += g.size) {
            int r = i / N, col = i % N, qstep = i ? acq : dcq;
            int64_t sum = 0;
            for (int j = 0; j < N; ++j)
                sum += int64_t(c.tmp[r * N + j]) * matrix[col * N + j];
            int q = zero ? 0 : round_div(sum * (1 << (shift + 4)), (INT64_C(1) << 28) * qstep);
            q = av1g_clip3(BD == 12 ? -131071 : -32767, BD == 12 ? 131071 : 32767, q);
            c.levels[off + r * p.side + col] = q;
            c.pixels[off + r * p.side + col] = av1g_dequant_coef<BD>(q, qstep, 1);
        }
        g.sync();
        constexpr int col_range = BD + 6 > 16 ? BD + 6 : 16;
        for (int r = g.lane; r < N; r += g.size) {
            int32_t line[N];
            for (int j = 0; j < N; ++j)
                line[j] = c.pixels[off + r * p.side + j];
            av1g_idct(line, N == 4 ? 2 : 3, BD + 8, &c.errors[g.lane]);
            for (int j = 0; j < N; ++j)
                c.tmp[r * N + j] =
                    av1g_clip3(-(1 << (col_range - 1)), (1 << (col_range - 1)) - 1, av1g_round2(line[j], shift));
        }
        g.sync();
        for (int col = g.lane; col < N; col += g.size) {
            int32_t line[N];
            for (int j = 0; j < N; ++j)
                line[j] = c.tmp[j * N + col];
            av1g_idct(line, N == 4 ? 2 : 3, col_range, &c.errors[g.lane]);
            for (int j = 0; j < N; ++j)
                c.pixels[off + j * p.side + col] = av1g_round2(line[j], 4);
        }
        g.sync();
    }
    for (int i = g.lane; i < N * N; i += g.size) {
        int r = i / N, col = i % N, pos = off + r * p.side + col;
        int sample = av1g_clip1<BD>(c.prediction[pos] + c.pixels[pos]);
        c.pixels[pos] = sample;
        int error = sample - int(p.src[(y + r) * stride + x + col]);
        unsigned mag = unsigned(abs(c.levels[pos]));
        // Signed-magnitude proxy for screening. The tile writer uses adaptive CDFs.
        unsigned bits = mag ? 1 + 2 * magnitude_bits(mag) : 0;
        int lambda = lossless ? 1 : acq * acq / 128 + 1;
        c.parts[g.lane] += uint64_t(error * error) + uint64_t(lambda) * bits;
    }
    g.sync();
}
AV1G_HD int candidate_mode(int i) {
    if (i >= 8)
        return AV1G_SMOOTH_PRED + i % 4;
    return i % 4 == 3 ? int(AV1G_DC_PRED) : i % 4;
}
template <int BD>
AV1G_HDI void evaluate(Group g, Candidate &c, const Plane &p, const Frame &f, int bx, int by, int candidate,
                       bool lossless) {
    c.parts[g.lane] = 0;
    c.errors[g.lane] = 0;
    const bool zero = candidate < 8 && candidate % 4 == 3, split = (candidate & 4) != 0;
    const int mode = candidate_mode(candidate);
    int side = p.side, step = (lossless || split) ? 4 : side;
    TileStart tile = f.tiles[(by / 8) * f.sb_cols + bx / 8];
    for (int dy = 0; dy < side; dy += step) {
        for (int dx = 0; dx < side; dx += step) {
            int x = bx * side + dx, y = by * side + dy;
            if (step == 4)
                transform_block<BD, 4>(g, c, p, x, y, tile, dx, dy, mode, f.dcq, f.acq, lossless, zero);
            else
                transform_block<BD, 8>(g, c, p, x, y, tile, dx, dy, mode, f.dcq, f.acq, false, zero);
        }
    }
    if (!g.lane) {
        // Approximate cost of signalling tx_depth and the extra transform headers.
        c.cost = split ? 4 * uint64_t(f.acq * f.acq / 128 + 1) : 0;
        for (int i = 0; i < g.size; ++i) {
            if (c.errors[i]) {
                c.cost = UINT64_MAX;
                break;
            }
            c.cost += c.parts[i];
        }
    }
}
AV1G_HD bool enabled(int i, const Plane &p, bool lossless, bool adaptive) {
    if (i >= 8)
        return adaptive && !lossless && p.candidates > 1;
    if (i >= 4 && (!adaptive || lossless || p.candidates == 1))
        return false;
    return i % 4 < p.candidates || (i % 4 == 3 && !lossless);
}
AV1G_HDI void commit(Group g, Candidate *c, const Plane &p, int bx, int by, bool lossless, bool adaptive) {
    int best = 0;
    for (int i = 1; i < (adaptive ? 16 : 4); ++i)
        if (enabled(i, p, lossless, adaptive) && c[i].cost < c[best].cost)
            best = i;
    Leaf &leaf = p.leaves[by * (p.stride / p.side) + bx];
    if (!g.lane) {
        leaf.mode = candidate_mode(best);
        leaf.tx_depth = (best & 4) != 0;
    }
    for (int i = g.lane; i < p.side * p.side; i += g.size) {
        leaf.levels[i] = c[best].levels[i];
        p.rec[(by * p.side + i / p.side) * p.stride + bx * p.side + i % p.side] = uint16_t(c[best].pixels[i]);
    }
}
template <int BD, bool Adaptive> __global__ void wave(const Frame *frames, int rank, bool lossless) {
    const Frame &f = frames[blockIdx.z];
    int bx = int(blockIdx.x) + max(0, rank - f.rows + 1), by = rank - bx;
    if (bx >= f.columns || by < 0 || by >= f.rows || int(blockIdx.y) >= f.channels)
        return;
    const Plane &p = f.planes[blockIdx.y];
    __shared__ Candidate c[Adaptive ? 16 : 4];
    int warp = threadIdx.x / 32, lane = threadIdx.x % 32;
    for (int i = warp; i < (Adaptive ? 16 : 4); i += blockDim.x / 32)
        if (enabled(i, p, lossless, Adaptive))
            evaluate<BD>({lane, 32}, c[i], p, f, bx, by, i, lossless);
    __syncthreads();
    if (!warp)
        commit({lane, 32}, c, p, bx, by, lossless, Adaptive);
}
template <int BD> void reference(const Frame &f, bool lossless) {
    Candidate c[4]{};
    for (int by = 0; by < f.rows; ++by)
        for (int bx = 0; bx < f.columns; ++bx) {
            for (int pl = 0; pl < f.channels; ++pl) {
                const Plane &p = f.planes[pl];
                for (int k = 0; k < 4; ++k)
                    if (enabled(k, p, lossless, false))
                        evaluate<BD>({0, 1}, c[k], p, f, bx, by, k, lossless);
                commit({0, 1}, c, p, bx, by, lossless, false);
            }
        }
}

struct Work {
    Frame host{}, device{};
    av1g_tiles layout{};
    std::vector<TileStart> tiles;
    DeviceBuffer<TileStart> dtiles;
    std::array<std::vector<uint16_t>, 3> source, rec;
    std::array<std::vector<Leaf>, 3> leaves;
    std::array<DeviceBuffer<uint16_t>, 3> dsource, drec;
    std::array<DeviceBuffer<Leaf>, 3> dleaves;

    void prepare(const Job &job, Decisions &out, int q, bool gpu, cudaStream_t stream) {
        out.fp = frame_parameters(job, q);
        const auto &fp = out.fp;
        const auto &im = *job.image;
        Frame &f = host;
        f.columns = (fp.width + 7) / 8;
        f.rows = (fp.height + 7) / 8;
        f.sb_cols = (f.columns + 7) / 8;
        f.channels = fp.monochrome ? 1 : 3;
        f.dcq = av1g_dc_q_bd(q, im.depth);
        f.acq = av1g_ac_q_bd(q, im.depth);
        if (av1g_tile_layout(fp.width, fp.height, -1, -1, &layout) != AV1G_OK)
            throw std::runtime_error("invalid tile layout");
        tiles.resize(size_t(f.sb_cols) * ((f.rows + 7) / 8));
        for (unsigned ty = 0; ty < layout.rows; ++ty)
            for (unsigned tx = 0; tx < layout.cols; ++tx) {
                const int x0 = layout.mi_col_starts[tx] / 2, y0 = layout.mi_row_starts[ty] / 2;
                for (unsigned y = y0 / 8; y < (layout.mi_row_starts[ty + 1] + 15) / 16; ++y)
                    for (unsigned x = x0 / 8; x < (layout.mi_col_starts[tx + 1] + 15) / 16; ++x)
                        tiles[y * f.sb_cols + x] = {x0, y0};
            }
        f.tiles = tiles.data();
        for (int p = 0; p < f.channels; ++p) {
            const int shift = p && fp.chroma_format == AV1G_CHROMA_420;
            const int side = 8 >> shift, stride = f.columns * side;
            const int width = (fp.width + shift) >> shift, height = (fp.height + shift) >> shift;
            const uint8_t *bytes = job.alpha ? im.alphaPlane : im.yuvPlanes[p];
            const size_t pitch = job.alpha ? im.alphaRowBytes : im.yuvRowBytes[p];
            source[p].resize(size_t(stride) * f.rows * side);
            rec[p].resize(source[p].size());
            leaves[p].resize(size_t(f.columns) * f.rows);
            for (int y = 0; y < f.rows * side; ++y) {
                const uint8_t *row = bytes + size_t(std::min(y, height - 1)) * pitch;
                for (int x = 0; x < stride; ++x) {
                    int sx = std::min(x, width - 1);
                    uint16_t sample = row[sx];
                    if (im.depth > 8)
                        std::memcpy(&sample, row + 2 * sx, 2);
                    source[p][size_t(y) * stride + x] = sample;
                }
            }
            f.planes[p] = {source[p].data(), rec[p].data(), leaves[p].data(), stride, side, p == 0 ? 3 : 1};
        }
        if (!gpu)
            return;
        device = f;
        dtiles.allocate(tiles.size());
        dtiles.upload(tiles.data(), stream);
        device.tiles = dtiles.ptr;
        for (int p = 0; p < f.channels; ++p) {
            dsource[p].allocate(source[p].size());
            dsource[p].upload(source[p].data(), stream);
            drec[p].allocate(rec[p].size());
            dleaves[p].allocate(leaves[p].size());
            auto &plane = device.planes[p];
            plane.src = dsource[p].ptr;
            plane.rec = drec[p].ptr;
            plane.leaves = dleaves[p].ptr;
        }
    }

    void walk(Decisions &out, int x, int y, int span) const {
        if (x >= host.columns || y >= host.rows)
            return;
        if (span > 1) {
            int half = span / 2;
            walk(out, x, y, half);
            walk(out, x + half, y, half);
            walk(out, x, y + half, half);
            walk(out, x + half, y + half, half);
            return;
        }
        size_t idx = size_t(y) * host.columns + x;
        av1g_block b{};
        b.bsize = AV1G_BLOCK_8X8;
        b.mi_col = 2 * x;
        b.mi_row = 2 * y;
        b.y_mode = leaves[0][idx].mode;
        b.tx_depth = leaves[0][idx].tx_depth;
        b.skip = 1;
        for (int p = 0; p < host.channels && b.skip; ++p) {
            const int side = host.planes[p].side;
            const auto *q = leaves[p][idx].levels;
            b.skip = std::all_of(q, q + side * side, [](int v) { return v == 0; });
        }
        out.blocks.push_back(b);
    }
    void finish(Decisions &out, bool verify) const {
        out.blocks.reserve(size_t(host.rows) * host.columns);
        for (unsigned ty = 0; ty < layout.rows; ++ty)
            for (unsigned tx = 0; tx < layout.cols; ++tx)
                for (unsigned y = layout.mi_row_starts[ty] / 2; y < layout.mi_row_starts[ty + 1] / 2; y += 8)
                    for (unsigned x = layout.mi_col_starts[tx] / 2; x < layout.mi_col_starts[tx + 1] / 2; x += 8)
                        walk(out, x, y, 8);
        auto record = out.view();
        if (av1g_layout(&record, 0, 0) != AV1G_ERR_CAPACITY)
            throw std::runtime_error("fixed layout sizing failed");
        out.first_tx.resize(out.blocks.size() + 1);
        out.tx.resize(record.n_txb);
        if (out.fp.bit_depth == 12)
            out.levels12.resize(record.n_coeffs);
        else
            out.levels.resize(record.n_coeffs);
        record = out.view();
        if (av1g_layout(&record, record.n_txb, record.n_coeffs) != AV1G_OK)
            throw std::runtime_error("fixed layout fill failed");
        for (const auto &t : out.tx) {
            const int p = t.plane, side = host.planes[p].side, x = 4 * t.x4, y = 4 * t.y4;
            const auto &leaf = leaves[p][size_t(y / side) * host.columns + x / side];
            const int n = t.tx_size == AV1G_TX_4X4 ? 4 : 8;
            for (int j = 0; j < n; ++j)
                for (int i = 0; i < n; ++i) {
                    int v = leaf.levels[(y % side + j) * side + x % side + i];
                    size_t k = size_t(t.coeff_off) + j * n + i;
                    if (out.fp.bit_depth == 12)
                        out.levels12[k] = v;
                    else
                        out.levels[k] = int16_t(v);
                }
        }
        if (!verify)
            return;
        for (int p = 0; p < host.channels; ++p) {
            const int sub = p && out.fp.chroma_format == AV1G_CHROMA_420;
            const int w = (out.fp.width + sub) >> sub, h = (out.fp.height + sub) >> sub;
            const int bytes = out.fp.bit_depth == 8 ? 1 : 2;
            out.recon[p].resize(size_t(w) * h * bytes);
            for (int y = 0; y < h; ++y) {
                auto *dest = out.recon[p].data() + size_t(y) * w * bytes;
                const uint16_t *src = rec[p].data() + size_t(y) * host.planes[p].stride;
                if (bytes == 2)
                    std::memcpy(dest, src, 2 * w);
                else
                    std::copy(src, src + w, dest);
            }
        }
    }
};
template <int BD>
void execute(const std::vector<std::unique_ptr<Work>> &work, const Frame *frames, int ranks, int diagonal,
             bool lossless, bool adaptive, cudaStream_t stream) {
    if (!frames) {
        for (const auto &w : work)
            reference<BD>(w->host, lossless);
        return;
    }
    for (int rank = 0; rank < ranks; ++rank) {
        dim3 grid(std::min(rank + 1, diagonal), 3, work.size());
        if constexpr (BD == 12) {
            if (adaptive) {
                wave<BD, true><<<grid, 256, 0, stream>>>(frames, rank, lossless);
                continue;
            }
        }
        wave<BD, false><<<grid, 128, 0, stream>>>(frames, rank, lossless);
    }
    check(cudaGetLastError(), "fixed wavefront");
}
} // namespace

void fixed_search(const std::vector<Job> &jobs, const Options &opts, std::vector<Decisions> &out, Timing &timing) {
    const bool gpu = opts.search != Search::fixed8_reference;
    const bool adaptive = opts.search == Search::full && opts.qindex != 0;
    std::unique_ptr<Stream> stream;
    if (gpu)
        stream = std::make_unique<Stream>();
    cudaStream_t st = stream ? static_cast<cudaStream_t>(*stream) : nullptr;
    std::vector<std::unique_ptr<Work>> work;
    std::vector<Frame> descriptors;
    DeviceBuffer<Frame> frames;
    int ranks = 0, diagonal = 0;
    for (size_t i = 0; i < jobs.size(); ++i) {
        work.emplace_back(std::make_unique<Work>());
        auto &w = *work.back();
        w.prepare(jobs[i], out[i], opts.qindex, gpu, st);
        out[i].fp.tx_mode_select = adaptive;
        ranks = std::max(ranks, w.host.columns + w.host.rows - 1);
        diagonal = std::max(diagonal, std::min(w.host.columns, w.host.rows));
        if (gpu) {
            descriptors.push_back(w.device);
            timing.device_bytes += sizeof(Frame) + w.tiles.size() * sizeof(TileStart);
            for (int p = 0; p < w.host.channels; ++p)
                timing.device_bytes += 4 * w.source[p].size() + sizeof(Leaf) * w.leaves[p].size();
        }
    }
    if (gpu) {
        frames.allocate(work.size());
        frames.upload(descriptors.data(), st);
    }
    const int depth = jobs.front().image->depth;
    if (depth == 8)
        execute<8>(work, frames.ptr, ranks, diagonal, opts.qindex == 0, adaptive, st);
    else if (depth == 10)
        execute<10>(work, frames.ptr, ranks, diagonal, opts.qindex == 0, adaptive, st);
    else
        execute<12>(work, frames.ptr, ranks, diagonal, opts.qindex == 0, adaptive, st);
    if (gpu) {
        for (auto &w : work)
            for (int p = 0; p < w->host.channels; ++p) {
                w->dleaves[p].download(w->leaves[p].data(), st);
                if (opts.verify_reconstruction)
                    w->drec[p].download(w->rec[p].data(), st);
            }
        check(cudaStreamSynchronize(st), "finish fixed search");
    }
    for (size_t i = 0; i < jobs.size(); ++i)
        work[i]->finish(out[i], opts.verify_reconstruction);
}
} // namespace archive_av1
