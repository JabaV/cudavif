#pragma once
#include "restoration_gpu.h"
#include <cuda_runtime.h>

namespace av1g {

struct RestorationBounds {
    int x0, y0, x1, y1;
};

inline __device__ RestorationBounds unit_bounds(const RestorationPlane &p, int unit) {
    const int cols = restoration_unit_count(p.width, p.unit_size);
    const int rows = restoration_unit_count(p.height, p.unit_size);
    const int col = unit % cols, row = unit / cols;
    return {col * p.unit_size, max(0, row * p.unit_size - p.stripe_offset),
            col + 1 == cols ? p.width : (col + 1) * p.unit_size,
            row + 1 == rows ? p.height : (row + 1) * p.unit_size - p.stripe_offset};
}

inline __device__ RestorationBounds band_bounds(const RestorationPlane &p, int y) {
    const int band = (y + p.stripe_offset) / p.stripe_height;
    return {0, max(0, band * p.stripe_height - p.stripe_offset), p.width,
            min(p.height, (band + 1) * p.stripe_height - p.stripe_offset)};
}

template<class Sample>
inline __device__ int reference_sample(const RestorationPlane &p, const RestorationBounds &band, int x, int y) {
    x = min(p.width - 1, max(0, x));
    if (y < band.y0 && band.y0 > 0)
        return static_cast<const Sample *>(p.deblocked)[size_t(max(y, band.y0 - 2)) * p.deblocked_stride + x];
    if (y >= band.y1 && band.y1 < p.height)
        return static_cast<const Sample *>(p.deblocked)[size_t(min(p.height - 1, min(y, band.y1 + 1))) * p.deblocked_stride + x];
    y = min(p.height - 1, max(0, y));
    return static_cast<const Sample *>(p.cdef)[size_t(y) * p.cdef_stride + x];
}

} // namespace av1g
