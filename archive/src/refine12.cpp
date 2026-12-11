#include "search.h"
#include "av1g/blockinfo.h"
#include "forward_search.h"
#include "internal.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace archive_av1 {
namespace {
struct TrialOutput {
    av1g_output v{};
    ~TrialOutput() { av1g_output_free(&v); }
};

// The GPU proposes geometry and modes. Quantization sees the original 12-bit
// samples and the exact predictor produced by the 12-bit writer at this leaf.
class NativeQuantizer : public av1g::TxbHook {
  public:
    NativeQuantizer(const Job &job, bool is_lossless)
        : im(*job.image), alpha(job.alpha), lossless(is_lossless) {}
    void on_txb12(av1g_txb &t, int32_t *levels, const uint16_t *prediction, int stride, int dc, int ac, int type,
                  int qm_level) override {
        const int plane = t.plane, tx = t.tx_size, w = av1g_tx_w(tx), h = av1g_tx_h(tx);
        const int sub = !alpha && plane && im.yuvFormat == AVIF_PIXEL_FORMAT_YUV420;
        const auto *source = alpha ? im.alphaPlane : im.yuvPlanes[plane];
        const size_t pitch = alpha ? im.alphaRowBytes : im.yuvRowBytes[plane];
        const int last_x = ((im.width + sub) >> sub) - 1, last_y = ((im.height + sub) >> sub) - 1;
        uint64_t zero_sse = 0;
        for (int y = 0; y < h; ++y) {
            const uint8_t *row = source + size_t(std::min(last_y, 4 * t.y4 + y)) * pitch;
            for (int x = 0; x < w; ++x) {
                uint16_t value;
                std::memcpy(&value, row + 2 * std::min(last_x, 4 * t.x4 + x), 2);
                const int diff = int(value) - prediction[y * stride + x];
                residual[y * w + x] = diff;
                zero_sse += uint64_t(diff * diff);
            }
        }
        const int n = av1g_tx_coeffs(tx);
        std::fill_n(levels, n, 0);
        if (!zero_sse)
            return;
        if (lossless) {
            if (tx != AV1G_TX_4X4 || type != AV1G_DCT_DCT)
                throw std::logic_error("invalid guided lossless transform");
            av1g_fwht4x4(residual.data(), levels);
            return;
        }
        const uint8_t *qm = av1g_qm(1, qm_level, plane, tx, type);
        const auto *scan = av1g_get_scan(tx, type);
        const int den = av1g_dq_denom(tx);
        av1g::fwd().forward(residual.data(), tx, type, transformed.data());
        for (int i = 0; i < n; ++i)
            transformed[i] *= double(den) / av1g_qm_step(i ? ac : dc, qm, i);
        const double lambda = 0.12 * (ac / 8.0) * (ac / 8.0);
        double best_cost = double(zero_sse) + lambda;
        for (double offset : {0.36, 0.50, 0.20}) {
            int eob = 0;
            double bits = 1.0;
            for (int k = 0; k < n; ++k) {
                const int i = scan[k];
                int magnitude = int(std::min(131071.0, std::floor(std::abs(transformed[i]) + offset)));
                candidate[i] = transformed[i] < 0 ? -magnitude : magnitude;
                if (magnitude) {
                    bits += 2 + std::log2(1.0 + magnitude) + .30 * (k - eob);
                    eob = k + 1;
                }
            }
            if (!eob)
                continue;
            av1g_dequant<12>(candidate.data(), dequant.data(), tx, dc, ac, qm);
            uint32_t errors = 0;
            av1g_inv_txfm2d<12>(dequant.data(), tx, type, inverse.data(), &errors);
            if (errors)
                continue;
            const bool flip_x = av1g_flip_lr(type), flip_y = av1g_flip_ud(type);
            uint64_t sse = 0;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const int pred = prediction[y * stride + x];
                    const int delta = inverse[(flip_y ? h - 1 - y : y) * w + (flip_x ? w - 1 - x : x)];
                    const int error = pred + residual[y * w + x] - av1g_clip1<12>(pred + delta);
                    sse += uint64_t(error * error);
                }
            double cost = double(sse) + lambda * bits;
            if (cost < best_cost) {
                best_cost = cost;
                std::copy_n(candidate.data(), n, levels);
            }
        }
    }

  private:
    const avifImage &im;
    const bool alpha, lossless;
    std::array<int, 4096> residual;
    std::array<double, 1024> transformed;
    std::array<int32_t, 1024> candidate, dequant;
    std::array<int32_t, 4096> inverse;
};

bool same_planes(const av1g_output &a, const av1g_output &b, int planes) {
    for (int p = 0; p < planes; ++p) {
        const size_t size = size_t(a.recon_w[p]) * a.recon_h[p] * 2;
        if (!a.recon[p] || !b.recon[p] || a.recon_w[p] != b.recon_w[p] || a.recon_h[p] != b.recon_h[p] ||
            std::memcmp(a.recon[p], b.recon[p], size))
            return false;
    }
    return true;
}
} // namespace

void refine12(Decisions &d, const Job &job, bool verify, av1g_output &out) {
    if (d.fp.bit_depth != 12 || !d.palettes.empty() || (job.alpha && (d.fp.base_q_idx || !d.fp.monochrome)))
        throw std::logic_error("invalid native 12-bit refinement record");
    auto rec = d.view();
    const int planes = d.fp.monochrome ? 1 : 3;
    av1g_encode_opts opts{0, -1};
    NativeQuantizer quant(job, !d.fp.base_q_idx);
    if (av1g::encode_with_hook(&rec, &opts, &out, &quant) != AV1G_OK)
        throw std::runtime_error(out.error);
    // Signalling skip can also change deblocking/CDEF or delta-q state. Only
    // retain a shorter serialization if its final display samples are identical.
    bool has_zero = false;
    for (size_t b = 0; b < d.blocks.size(); ++b) {
        bool zero = std::all_of(d.tx.begin() + d.first_tx[b], d.tx.begin() + d.first_tx[b + 1],
                                [](const av1g_txb &tx) { return !tx.eob; });
        d.blocks[b].skip = zero;
        has_zero |= zero;
    }
    if (has_zero) {
        TrialOutput skipped;
        if (av1g_encode(&rec, &opts, &skipped.v) == AV1G_OK && skipped.v.obu_size < out.obu_size &&
            same_planes(out, skipped.v, planes))
            std::swap(out, skipped.v);
        else
            for (auto &block : d.blocks)
                block.skip = 0;
    }
    if (!verify)
        return;
    TrialOutput replay;
    if (av1g_encode(&rec, &opts, &replay.v) != AV1G_OK || !same_planes(out, replay.v, planes) ||
        out.obu_size != replay.v.obu_size || std::memcmp(out.obu, replay.v.obu, out.obu_size))
        throw std::runtime_error("native 12-bit reconstruction or syntax changed on decision replay");
    for (int p = 0; p < planes; ++p)
        d.recon[p].assign(replay.v.recon[p],
                          replay.v.recon[p] + size_t(replay.v.recon_w[p]) * replay.v.recon_h[p] * 2);
}
} // namespace archive_av1
