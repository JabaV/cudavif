#include "aom/aom_decoder.h"
#include "aom/aomdx.h"
#include "av1/decoder/accounting.h"
#include "av1/decoder/inspection.h"
#include "av1/common/common_data.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

struct Grid {
    insp_frame_data frame{};
    unsigned width = 0, height = 0;
    std::map<std::pair<std::string, std::string>, uint64_t> area;
};

static std::string dimensions(int w, int h) {
    return std::to_string(w) + "x" + std::to_string(h);
}

static void inspect_grid(void *decoder, void *opaque) {
    auto &g = *static_cast<Grid *>(opaque);
    ifd_inspect(&g.frame, decoder, 0);
    for (unsigned y = 0; y < g.height; y += 4) {
        for (unsigned x = 0; x < g.width; x += 4) {
            const auto &mi = g.frame.mi_grid[(y / 4) * g.frame.mi_cols + x / 4];
            const uint64_t pixels = std::min(4u, g.width - x) * std::min(4u, g.height - y);
            g.area[{"block", dimensions(block_size_wide[mi.bsize], block_size_high[mi.bsize])}] += pixels;
            g.area[{"transform", dimensions(tx_size_wide[mi.tx_size], tx_size_high[mi.tx_size])}] += pixels;
            g.area[{"luma_mode", std::to_string(mi.mode)}] += pixels;
            g.area[{"qindex", std::to_string(mi.current_qindex)}] += pixels;
        }
    }
}

// Build against the pinned libaom decoder with CONFIG_ACCOUNTING=1.
// Each input is a single, one-tile, low-overhead AV1 still-image sample.
int main(int argc, char **argv) {
    if (argc != 2 && argc != 3)
        return 2;
    std::ifstream file(argv[1], std::ios::binary);
    const std::vector<uint8_t> data{std::istreambuf_iterator<char>(file), {}};
    if (data.empty())
        return 1;
    aom_codec_ctx_t codec{};
    aom_codec_dec_cfg_t config{};
    config.threads = 1;
    if (aom_codec_dec_init(&codec, aom_codec_av1_dx(), &config, 0) != AOM_CODEC_OK)
        return 1;
    Grid grid;
    if (argc == 3) {
        aom_codec_stream_info_t info{};
        if (aom_codec_peek_stream_info(aom_codec_av1_dx(), data.data(), data.size(), &info) != AOM_CODEC_OK)
            return 1;
        grid.width = info.w;
        grid.height = info.h;
        ifd_init(&grid.frame, info.w, info.h);
        aom_inspect_init hook{inspect_grid, &grid};
        if (aom_codec_control(&codec, AV1_SET_INSPECTION_CALLBACK, &hook) != AOM_CODEC_OK)
            return 1;
    }
    Accounting *account = nullptr;
    int status = 1;
    Av1DecodeReturn inspected{};
    if (aom_codec_decode(&codec, data.data(), data.size(), argc == 3 ? &inspected : nullptr) == AOM_CODEC_OK &&
        aom_codec_control(&codec, AV1_GET_ACCOUNTING, &account) == AOM_CODEC_OK && account) {
        const auto &syms = account->syms;
        std::vector<uint64_t> eighth_bits(syms.dictionary.num_strs), samples(syms.dictionary.num_strs);
        for (int i = 0; i < syms.num_syms; ++i) {
            const auto &symbol = syms.syms[i];
            eighth_bits[symbol.id] += symbol.bits;
            samples[symbol.id] += symbol.samples;
        }
        std::cout << "element,eighth_bits,samples\n";
        for (int i = 0; i < syms.dictionary.num_strs; ++i)
            std::cout << syms.dictionary.strs[i] << ',' << eighth_bits[i] << ',' << samples[i] << '\n';
        status = 0;
    } else {
        std::cerr << aom_codec_error(&codec) << '\n';
    }
    if (argc == 3) {
        ifd_clear(&grid.frame);
        std::ofstream out(argv[2]);
        out << "field,value,visible_pixels\n";
        for (const auto &value : grid.area)
            out << value.first.first << ',' << value.first.second << ',' << value.second << '\n';
        if (!out || grid.area.empty())
            status = 1;
    }
    aom_codec_destroy(&codec);
    return status;
}
