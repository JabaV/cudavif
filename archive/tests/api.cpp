#include "archive_encoder.h"
#include <cuda_runtime_api.h>
#include <cstring>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>

namespace {
struct Raster {
    static constexpr unsigned width = 41, height = 19;
    std::unique_ptr<avifImage, decltype(&avifImageDestroy)> image;
    std::array<std::vector<uint8_t>, 4> bytes;
    explicit Raster(unsigned depth)
        : image(avifImageCreate(width, height, depth, AVIF_PIXEL_FORMAT_YUV444), avifImageDestroy) {
        if (!image)
            throw std::bad_alloc();
        image->colorPrimaries = 1;
        image->transferCharacteristics = 13;
        image->matrixCoefficients = 6;
        const unsigned pitch = width * (depth == 8 ? 1 : 2) + 7;
        for (unsigned p = 0; p < 4; ++p) {
            bytes[p].assign(1 + pitch * height, 0x91);
            uint8_t *data = bytes[p].data() + 1;
            for (unsigned y = 0; y < height; ++y)
                for (unsigned x = 0; x < width; ++x) {
                    const uint16_t value = (59 * x + 17 * y + 211 * p) % (1u << depth);
                    if (depth == 8)
                        data[y * pitch + x] = uint8_t(value);
                    else
                        std::memcpy(data + y * pitch + 2 * x, &value, 2);
                }
            if (p == 3) {
                image->alphaPlane = data;
                image->alphaRowBytes = pitch;
            } else {
                image->yuvPlanes[p] = data;
                image->yuvRowBytes[p] = pitch;
            }
        }
        image->imageOwnsYUVPlanes = AVIF_FALSE;
        image->imageOwnsAlphaPlane = AVIF_FALSE;
    }
};
} // namespace
int main() {
    Raster eight(8), ten(10), twelve(12), subsampled8(8), subsampled10(10);
    subsampled8.image->yuvFormat = AVIF_PIXEL_FORMAT_YUV420;
    subsampled10.image->yuvFormat = AVIF_PIXEL_FORMAT_YUV420;
    std::vector<const avifImage *> batch{twelve.image.get(), nullptr, eight.image.get(), ten.image.get(),
                                         subsampled10.image.get(), eight.image.get(), subsampled8.image.get()};
    archive_av1::Options opt;
    opt.qindex = 35;
    opt.verify_reconstruction = true;
    opt.return_obu = true;
    auto run = [&] { return archive_av1::encode(batch, opt); };
    auto original = run();
    if (original.size() != batch.size() || original[1].error.empty() || !original[1].avif.empty())
        return 1;
    for (size_t i : {0, 2, 3, 4, 5, 6}) {
        if (original[i].avif.empty() || !original[i].error.empty()) {
            std::cerr << original[i].error << '\n';
            return 1;
        }
        auto single_options = opt;
        single_options.verify_reconstruction = false;
        auto single = archive_av1::encode({batch[i]}, single_options);
        if (single[0].avif != original[i].avif) {
            std::cerr << "batch composition or verification changed output at " << i << '\n';
            return 1;
        }
    }
#ifndef ARCHIVE_FIXED_ONLY
    auto pooled_options = opt;
    pooled_options.verify_reconstruction = false;
    pooled_options.max_batch = 2;
    pooled_options.output_pool_images = 8;
    auto pooled = archive_av1::encode(batch, pooled_options);
    for (size_t i : {0, 2, 3, 4, 5, 6}) {
        if (!pooled[i].error.empty() || pooled[i].avif != original[i].avif || pooled[i].obu != original[i].obu) {
            std::cerr << "pooled AVIF or sample disagrees at " << i << ' ' << pooled[i].error << '\n';
            return 1;
        }
        if (pooled[i].timing.output_pool_images != (i ? 5 : 0)) {
            std::cerr << "unexpected size of pooled AVIF transfer at " << i << '\n';
            return 1;
        }
    }
    pooled_options.output_pool_byte_threshold = 1;
    auto byte_limited = archive_av1::encode(batch, pooled_options);
    for (size_t i : {0, 2, 3, 4, 5, 6}) {
        const size_t expected = i == 0 ? 0 : i == 6 ? 1 : 2;
        if (byte_limited[i].avif != original[i].avif || byte_limited[i].obu != original[i].obu ||
            !byte_limited[i].error.empty() || byte_limited[i].timing.output_pool_images != expected) {
            std::cerr << "unexpected result with byte threshold at " << i << '\n';
            return 1;
        }
    }
#endif
    // Reset only this test process's primary context. Constant tables and streams
    // from the old context cannot be reused by subsequent library calls.
    if (cudaDeviceReset() != cudaSuccess)
        return 1;
    auto first = std::async(std::launch::async, run);
    auto second = run();
    auto other = first.get();
    for (size_t i : {0, 2, 3, 4, 5, 6}) {
        if (original[i].avif != other[i].avif || original[i].avif != second[i].avif) {
            std::cerr << "result changed after context reset or concurrent encode at " << i << ' '
                      << other[i].error << ' ' << second[i].error << '\n';
            return 1;
        }
    }
    opt.qindex = 0;
    auto lossless = run();
    for (size_t i : {0, 2, 3, 4, 5, 6})
        if (lossless[i].avif.empty() || !lossless[i].error.empty()) {
            std::cerr << lossless[i].error << '\n';
            return 1;
        }
    return 0;
}
