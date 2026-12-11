// Loop restoration side data used by the search and the still-picture writer.
#pragma once
#include "av1g/av1g.h"
#include "av1g/hd.h"
#include <vector>

namespace av1g {

struct WienerTaps {
    int8_t x[3] = {3, -7, 15};
    int8_t y[3] = {3, -7, 15};
};

struct WienerUnit {
    WienerTaps taps;
    bool enabled = false;
};

struct SgrUnit {
    int8_t weight[2] = {-32, 31};
    uint8_t set = 0;
    bool enabled = false;
};

AV1G_HD bool sgr_uses_radius2(int set) { return set < 10 || set >= 14; }
AV1G_HD bool sgr_uses_radius1(int set) { return set < 14; }

struct RestorationFrame {
    int unit_size = 64;
    int chroma_shift = 0;

    // Maps are in raster order. At most one map per plane may be populated.
    std::vector<WienerUnit> wiener[3];
    std::vector<SgrUnit> sgr[3];
    unsigned type(int p) const { return !sgr[p].empty() ? 3 : !wiener[p].empty() ? 2 : 0; }
};

AV1G_HD int restoration_unit_count(int side, int unit_size) {
    const int count = (side + unit_size / 2) / unit_size;
    return count ? count : 1;
}

// Encode an unsigned literal using the finite recentered subexponential code.
template<class Sink>
AV1G_HD void restoration_literal(Sink &sink, unsigned value, int bits) {
    for (int bit = bits - 1; bit >= 0; --bit)
        sink.bit((value >> bit) & 1);
}

template<class Sink>
AV1G_HD void restoration_subexp(Sink &sink, int count, int k, int ref, int value) {
    if (2 * ref > count) {
        ref = count - 1 - ref;
        value = count - 1 - value;
    }
    const int centered = value > 2 * ref ? value : value >= ref ? 2 * (value - ref) : 2 * (ref - value) - 1;
    int first = 0;
    for (int i = 0;; ++i) {
        const int bits = i ? k + i - 1 : k;
        const int block = 1 << bits;
        if (count <= first + 3 * block) {
            const int n = count - first;
            const int v = centered - first;
            int length = 0;
            while ((1 << length) < n) ++length;
            const int short_count = (1 << length) - n;
            if (v < short_count)
                restoration_literal(sink, v, length - 1);
            else
                restoration_literal(sink, v + short_count, length);
            return;
        }
        const bool more = centered >= first + block;
        sink.bit(more);
        if (!more) {
            restoration_literal(sink, centered - first, bits);
            return;
        }
        first += block;
    }
}

template<class Sink>
AV1G_HD void wiener_write_taps(Sink &sink, const WienerTaps &previous, const WienerTaps &next, bool chroma) {
    // AV1 Wiener sends vertical taps first. The outer tap is omitted for chroma.
    constexpr int limit[3] = {-5, -23, -17};
    for (int axis = 0; axis < 2; ++axis) {
        const int8_t *from = axis ? previous.x : previous.y;
        const int8_t *to = axis ? next.x : next.y;
        for (int t = chroma ? 1 : 0; t < 3; ++t)
            restoration_subexp(sink, 1 << (4 + t), 1 + t, from[t] - limit[t], to[t] - limit[t]);
    }
}

template<class Sink>
AV1G_HD void sgr_write_unit(Sink &sink, SgrUnit &previous, const SgrUnit &next) {
    restoration_literal(sink, next.set, 4);
    if (sgr_uses_radius2(next.set)) {
        restoration_subexp(sink, 128, 4, previous.weight[0] + 96, next.weight[0] + 96);
        previous.weight[0] = next.weight[0];
    } else
        previous.weight[0] = 0;
    if (sgr_uses_radius1(next.set)) {
        restoration_subexp(sink, 128, 4, previous.weight[1] + 32, next.weight[1] + 32);
        previous.weight[1] = next.weight[1];
    } else {
        const int implied = 128 - previous.weight[0];
        previous.weight[1] = implied > 95 ? 95 : implied;
    }
}

// The reference writer emits the restoration syntax for a previously selected frame.
// Reconstruction for this entry point is supplied by the restoration pipeline.
int encode_with_restoration(av1g_decision_record *rec, const RestorationFrame &restoration, av1g_output *out);

} // namespace av1g
