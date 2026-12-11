#pragma once

#include "av1g/dsp.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace av1g {
// ---------------------------------------------------------------------------
// forward transforms derived from the exact inverse
// ---------------------------------------------------------------------------
struct FwdTx {
    // F[kind][log2n] = inverse of the n x n matrix of the 1-D inverse transform
    std::vector<double> F[3][7];
    FwdTx() {
        for (int k = 0; k < 3; k++)
            for (int ln = 2; ln <= 6; ln++) {
                if (k == AV1G_K_ADST && ln > 4) continue;
                if (k == AV1G_K_IDT && ln > 5) continue;
                const int n = 1 << ln;
                std::vector<double> M((size_t)n * n);
                const int A = 1 << 14;
                for (int j = 0; j < n; j++) {
                    int32_t T[64] = {0};
                    T[j] = A;
                    uint32_t err = 0;
                    av1g_inv_1d(T, k, ln, 31, &err);
                    for (int i = 0; i < n; i++) M[(size_t)i * n + j] = (double)T[i] / A;
                }
                F[k][ln] = invert(M, n);
            }
    }
    static std::vector<double> invert(std::vector<double> a, int n) {
        std::vector<double> inv((size_t)n * n, 0.0);
        for (int i = 0; i < n; i++) inv[(size_t)i * n + i] = 1.0;
        for (int c = 0; c < n; c++) {
            int p = c;
            for (int r = c + 1; r < n; r++) if (fabs(a[(size_t)r * n + c]) > fabs(a[(size_t)p * n + c])) p = r;
            if (p != c)
                for (int k = 0; k < n; k++) { std::swap(a[(size_t)c * n + k], a[(size_t)p * n + k]); std::swap(inv[(size_t)c * n + k], inv[(size_t)p * n + k]); }
            double d = a[(size_t)c * n + c];
            for (int k = 0; k < n; k++) { a[(size_t)c * n + k] /= d; inv[(size_t)c * n + k] /= d; }
            for (int r = 0; r < n; r++)
                if (r != c) {
                    double f = a[(size_t)r * n + c];
                    if (f != 0.0)
                        for (int k = 0; k < n; k++) { a[(size_t)r * n + k] -= f * a[(size_t)c * n + k]; inv[(size_t)r * n + k] -= f * inv[(size_t)c * n + k]; }
                }
        }
        return inv;
    }
    // residual (h x w, row-major) -> Dequant-domain coefficients (th x tw)
    void forward(const int *res, int txSz, int txType, double *out) const {
        const int lw = AV1G_T(Tx_Width_Log2)[txSz], lh = AV1G_T(Tx_Height_Log2)[txSz];
        const int w = 1 << lw, h = 1 << lh, tw = w > 32 ? 32 : w, th = h > 32 ? 32 : h;
        const int rk = av1g_row_kind(txType), ck = av1g_col_kind(txType);
        const double *Fr = F[rk][lw].data(), *Fc = F[ck][lh].data();
        const int fud = av1g_flip_ud(txType), flr = av1g_flip_lr(txType);
        double rect = (lw - lh == 1 || lh - lw == 1) ? 2896.0 / 4096.0 : 1.0;
        double scale = (double)(1 << (AV1G_T(Transform_Row_Shift)[txSz] + 4)) / rect;
        // tmp = Fc * R  (only th rows needed)
        static thread_local double tmp[64 * 64];
        for (int i = 0; i < th; i++)
            for (int j = 0; j < w; j++) {
                double s = 0;
                for (int k = 0; k < h; k++) {
                    int yy = fud ? h - 1 - k : k, xx = flr ? w - 1 - j : j;
                    s += Fc[(size_t)i * h + k] * res[yy * w + xx];
                }
                tmp[i * w + j] = s;
            }
        for (int i = 0; i < th; i++)
            for (int j = 0; j < tw; j++) {
                double s = 0;
                for (int k = 0; k < w; k++) s += tmp[i * w + k] * Fr[(size_t)j * w + k];
                out[i * tw + j] = s * scale;
            }
    }
};

inline const FwdTx &fwd() {
    static FwdTx f;
    return f;
}

} // namespace av1g
