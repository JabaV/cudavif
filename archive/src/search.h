#pragma once

#include "archive_encoder.h"
#include "av1g/av1g.h"
#include <chrono>

class GpTilePool;

namespace archive_av1 {

using Clock = std::chrono::steady_clock;
inline double milliseconds(Clock::time_point since) {
    return std::chrono::duration<double, std::milli>(Clock::now() - since).count();
}

struct Decisions {
    av1g_frame_params fp{};
    bool refine_native12 = false;
    std::vector<av1g_block> blocks;
    std::vector<uint32_t> first_tx;
    std::vector<av1g_txb> tx;
    std::vector<int16_t> levels;
    std::vector<int32_t> levels12;
    std::vector<uint8_t> device_obu;
    std::vector<av1g_palette> palettes;
    std::vector<uint8_t> color_map;
    std::array<std::vector<uint8_t>, 3> recon;

    av1g_decision_record view();
};
struct Job {
    const avifImage *image;
    bool alpha;
};

av1g_frame_params frame_parameters(const Job &job, int qindex);
void fixed_search(const std::vector<Job> &jobs, const Options &options, std::vector<Decisions> &out,
                  Timing &timing);
#ifdef ARCHIVE_FULL_SEARCH
void refine12(Decisions &d, const Job &job, bool verify, av1g_output &out);
void full_search(const std::vector<Job> &jobs, const Options &options, bool alternate, std::vector<Decisions> &out,
                 Timing &timing, GpTilePool *pool = nullptr);
#endif
} // namespace archive_av1
