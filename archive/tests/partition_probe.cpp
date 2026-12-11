#include "kernels.h"
#include "av1g/blockinfo.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void checked(cudaError_t result) {
    if (result != cudaSuccess)
        throw std::runtime_error(cudaGetErrorString(result));
}

template <typename T>
void copy(T *to, const T *from, size_t count, cudaMemcpyKind direction, cudaStream_t stream) {
    checked(cudaMemcpyAsync(to, from, count * sizeof(T), direction, stream));
    checked(cudaStreamSynchronize(stream));
}

int block_size(int w, int h) {
    for (int b = 0; b < GP_NSHAPES; ++b)
        if (4 * av1g_bw4(b) == w && 4 * av1g_bh4(b) == h)
            return b;
    throw std::invalid_argument("unsupported forced block shape");
}
} // namespace

// Runs only in archive-partition-probe. The last coded SB contains one complete
// 8, 16, 32 or 64 pixel square (part of its last row/column may be padding).
// When the square is smaller than the SB, the forced ancestor splits have
// exactly one in-frame child. No predecessor can use the candidate's pixels.
void archive_probe_dp(const GpBatch &batch, const GpParams &params, cudaStream_t stream, int depth) {
    gp_launch_dp(batch, params, stream, depth);
    const char *env = std::getenv("ARCHIVE_PROBE_TREE");
    const std::string branch = env ? env : "original";
    if (branch == "original")
        return;
    if (branch != "none" && branch != "split" && branch != "horz" && branch != "vert" && branch != "split4" && branch != "split8")
        throw std::invalid_argument("unknown partition probe branch");
    constexpr float missing_cost = 3.0e38f; // GP_INF in dev_common.cuh
    std::vector<GpImage> images(batch.nimg);
    copy(images.data(), batch.img, images.size(), cudaMemcpyDeviceToHost, stream);
    for (const auto &im : images) {
        const int x = 64 * (im.sbCols - 1), y = 64 * (im.sbRows - 1);
        const int n = im.MiCols * 4 - x;
        if (n != im.MiRows * 4 - y || (n != 8 && n != 16 && n != 32 && n != 64) || im.mono || im.ssx || im.ssy)
            throw std::invalid_argument("probe requires 4:4:4 and a square final coded region");
        const uint32_t sb = im.sbBase + im.sbCols * im.sbRows - 1;
        std::vector<GpLeaf> leaves;
        auto leaf = [&](int dx, int dy, int w, int h) {
            const int bs = block_size(w, h);
            const int bx = (x + dx) / w, by = (y + dy) / h;
            if (bx >= im.shNbx[bs] || by >= im.shNby[bs])
                throw std::runtime_error("shape missing from analysis");
            GpBlockRes record{};
            copy(&record, batch.blk + im.shOff[bs] + by * im.shNbx[bs] + bx, 1,
                 cudaMemcpyDeviceToHost, stream);
            if (!record.ncand || !std::isfinite(record.J) || record.J >= missing_cost)
                throw std::runtime_error("candidate missing from analysis");
            leaves.push_back({uint8_t(bs), uint8_t(dx / 4), uint8_t(dy / 4), 0});
        };
        if (branch == "split4" || branch == "split8") {
            const int stop = branch == "split4" ? 4 : 8;
            auto divide = [&](auto &self, int dx, int dy, int side) -> void {
                if (side == stop) {
                    leaf(dx, dy, side, side);
                    return;
                }
                for (int k = 0; k < 4; ++k)
                    self(self, dx + (k & 1) * (side / 2), dy + (k >> 1) * (side / 2), side / 2);
            };
            divide(divide, 0, 0, n);
        } else {
            const int w = (branch == "split" || branch == "vert") ? n / 2 : n;
            const int h = (branch == "split" || branch == "horz") ? n / 2 : n;
            for (int dy = 0; dy < n; dy += h)
                for (int dx = 0; dx < n; dx += w)
                    leaf(dx, dy, w, h);
        }
        const auto count = static_cast<uint16_t>(leaves.size());
        copy(batch.leaves + size_t(sb) * GP_MAX_LEAVES, leaves.data(), count, cudaMemcpyHostToDevice, stream);
        copy(batch.leafCountW + sb, &count, 1, cudaMemcpyHostToDevice, stream);
    }
}

// Capture the already published, unfiltered planes and spatial context maps
// before the last superblock. A test compares these bytes across every branch.
void archive_probe_recon(const GpBatch &batch, const GpParams &params, const uint32_t *list,
                         uint32_t n420, uint32_t n444, cudaStream_t stream, int depth) {
    if (const char *directory = std::getenv("ARCHIVE_PROBE_PREFIX")) {
        std::vector<uint32_t> ids(n420 + n444);
        std::vector<GpImage> images(batch.nimg);
        copy(ids.data(), list, ids.size(), cudaMemcpyDeviceToHost, stream);
        copy(images.data(), batch.img, images.size(), cudaMemcpyDeviceToHost, stream);
        for (int index = 0; index < batch.nimg; ++index) {
            const auto &im = images[index];
            const uint32_t last = im.sbBase + im.sbCols * im.sbRows - 1;
            if (std::find(ids.begin(), ids.end(), last) == ids.end())
                continue;
            if (im.mono || im.ssx || im.ssy || im.tileCols != 1 || im.tileRows != 1)
                throw std::invalid_argument("prefix audit requires one 4:4:4 color tile");
            std::ofstream out(std::filesystem::path(directory) / (std::to_string(index) + ".bin"), std::ios::binary);
            const int mx = 16 * (im.sbCols - 1), my = 16 * (im.sbRows - 1);
            auto write_prefix = [&](const uint8_t *src, int pitch, int x, int y, int width, int height) {
                auto put = [&](int start_row, int cols, int rows) {
                    if (!rows || !cols)
                        return;
                    std::vector<uint8_t> data(size_t(cols) * rows);
                    checked(cudaMemcpy2DAsync(data.data(), cols, src + size_t(start_row) * pitch, pitch, cols, rows,
                                              cudaMemcpyDeviceToHost, stream));
                    checked(cudaStreamSynchronize(stream));
                    out.write(reinterpret_cast<const char *>(data.data()), data.size());
                };
                put(0, width, y);
                put(y, x, height - y);
            };
            const int bytes = depth == 8 ? 1 : 2;
            for (int p = 0; p < 3; ++p)
                write_prefix(im.rec[p], im.rpitch[p] * bytes, mx * 4 * bytes, my * 4,
                             im.MiCols * 4 * bytes, im.MiRows * 4);
            for (const auto *map : {im.mYMode, im.mUVMode, im.mSkip, im.mMiSize, im.mTx, im.cLvl[0], im.cLvl[1],
                                    im.cLvl[2], im.cDc[0], im.cDc[1], im.cDc[2]})
                write_prefix(map, im.MiCols, mx, my, im.MiCols, im.MiRows);
            out.close();
            if (!out)
                throw std::runtime_error("failed to write the branch input snapshot");
        }
    }
    gp_launch_recon(batch, params, list, n420, n444, stream, depth);
}
