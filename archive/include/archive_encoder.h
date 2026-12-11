#pragma once

#include <avif/avif.h>
#include <array>
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

namespace archive_av1 {

enum class Search { full, fixed8_cuda, fixed8_reference };

struct Options {
#ifdef ARCHIVE_FIXED_ONLY
    Search search = Search::fixed8_cuda;
#else
    Search search = Search::full;
#endif
    int qindex = 48; // 0 encodes all planes losslessly
    bool verify_reconstruction = false;
    int device = 0;
    bool return_obu = false;
    unsigned max_batch = 8;
    unsigned writer_threads = 3;
    unsigned output_pool_images = 0; // zero disables pooling; available in full 8/10-bit mode
    unsigned finalists = 1; // full search: a second complete candidate can replace a Pareto-dominated primary
    uint64_t output_pool_byte_threshold = 64ull * 1024 * 1024; // zero uses only the image count
};

struct Timing {
    double search_ms = 0; // whole batch, shared by results in that batch
    double analysis_ms = 0, partition_ms = 0, recon_ms = 0, download_ms = 0;
    double writer_ms = 0, mux_ms = 0;
    double entropy_batch_ms = 0;
    uint64_t device_bytes = 0;
    std::size_t output_pool_images = 0, output_pool_bytes = 0;
    std::size_t search_batch_images = 0;  // admitted primary colour batch, after fallback splits
};

struct Result {
    std::vector<uint8_t> avif;
    std::array<std::vector<uint8_t>, 2> obu;            // color, alpha (when requested)
    std::array<std::vector<uint8_t>, 4> reconstruction; // cropped, native-depth Y/U/V/A
    std::string error;
    Timing timing;
    unsigned alternate_mask = 0; // one bit per chosen alternate sample (color, alpha)
};

// Synchronous. Images borrow host planes from the caller until this function returns.
// A result at the same index belongs to the corresponding input. Failures have no AVIF.
// Alpha is always encoded losslessly.
std::vector<Result> encode(const std::vector<const avifImage *> &images, const Options &options);

} // namespace archive_av1
