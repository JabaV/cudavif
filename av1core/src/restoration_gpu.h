#pragma once
#include "restoration.h"
#include <cuda_runtime_api.h>

namespace av1g {

struct RestorationPlane {
    const void *original;
    const void *deblocked;
    const void *cdef;
    int width, height;
    int original_stride, deblocked_stride, cdef_stride; // samples
    int unit_size, stripe_height, stripe_offset;
    int bit_depth;
    bool chroma;
};

// Select Wiener per unit with a rate penalty in squared sample units per bit.
// The three inputs and optional output are device planes. Unit decisions are returned
// in host raster order. A negative penalty applies supplied decisions instead of fitting.
cudaError_t wiener_plane(const RestorationPlane &plane, double penalty, std::vector<WienerUnit> &units,
                         void *output, int output_stride, cudaStream_t stream);

// The same geometry and rate units for SGRPROJ. A negative penalty applies
// supplied decisions with the normative integer projection.
cudaError_t sgr_plane(const RestorationPlane &plane, double penalty, std::vector<SgrUnit> &units,
                      void *output, int output_stride, cudaStream_t stream);

} // namespace av1g
