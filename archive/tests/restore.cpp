#include "av1g/av1g.h"
#include "av1g/blockinfo.h"
#include "av1g/dsp.h"
#include "av1g/gpu_postfilter.h"
#include "cuda_buffer.h"
#include "restoration_gpu.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>

using archive_av1::check;
using archive_av1::DeviceBuffer;
using archive_av1::Stream;
using Bytes = std::vector<uint8_t>;

static Bytes read_file(const char *name) {
    std::ifstream f(name, std::ios::binary);
    if (!f) throw std::runtime_error(std::string("open ") + name);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

static void save(const char *name, const uint8_t *data, size_t size) {
    std::ofstream f(name, std::ios::binary);
    if (!f.write(reinterpret_cast<const char *>(data), size))
        throw std::runtime_error(std::string("write ") + name);
}

struct Coded {
    av1g_output o{};
    ~Coded() { av1g_output_free(&o); }
};

int main(int argc, char **argv) try {
    if (argc < 9 || argc > 11) {
        std::fputs("usage: archive-restoration-replay FILE.obu SOURCE.yuv OUTPUT.avif EXPECTED.yuv unitsize chroma_shift wiener_mask rate_scale [sgr_mask [luma_cdef_scale]]\n", stderr);
        return 2;
    }
    const Bytes obu = read_file(argv[1]), original = read_file(argv[2]);
    av1g_parsed *parsed_raw = nullptr;
    const int status = av1g_parse(obu.data(), obu.size(), &parsed_raw);
    const std::unique_ptr<av1g_parsed, decltype(&av1g_parsed_free)> parsed(parsed_raw, av1g_parsed_free);
    if (status || !parsed)
        throw std::runtime_error(parsed ? parsed->error : "cannot parse source AV1 sample");
    auto &rec = parsed->rec;
    auto &fp = rec.fp;
    const int bd = av1g_bit_depth(&fp), count = fp.monochrome ? 1 : 3, bps = bd > 8 ? 2 : 1;
    if (av1g_lossless(&fp))
        throw std::runtime_error("restoration requires a lossy source AV1 sample");
    av1g::RestorationFrame map;
    map.unit_size = std::stoi(argv[5]);
    map.chroma_shift = std::stoi(argv[6]);
    const int mask = std::stoi(argv[7]);
    const double rate_scale = std::stod(argv[8]);
    const int sgr_mask = argc >= 10 ? std::stoi(argv[9]) : 0;
    if ((map.unit_size != 64 && map.unit_size != 128 && map.unit_size != 256) ||
        (map.chroma_shift != 0 && (map.chroma_shift != 1 || fp.monochrome || fp.chroma_format != AV1G_CHROMA_420)) ||
        (mask & sgr_mask) || ((mask | sgr_mask) & ~((1 << count) - 1)) || !std::isfinite(rate_scale))
        throw std::runtime_error("invalid restoration geometry, plane masks or rate scale");
    const double q = av1g_dc_q_bd(fp.base_q_idx, bd);
    const double bit_cost = rate_scale * q * q * (3.3 + 0.0015 * q) / 2048.0;
    Coded before, after;
    const av1g_encode_opts pre{AV1G_ENC_PREFILTER_RECON, (int)parsed->seq_level_idx};
    if (av1g_encode(&rec, &pre, &before.o)) throw std::runtime_error(before.o.error);
    if (obu.size() != before.o.obu_size || !std::equal(obu.begin(), obu.end(), before.o.obu))
        throw std::runtime_error("the original AV1 stream did not replay byte-for-byte");

    if (argc >= 11 && fp.enable_cdef) {
        const double factor = std::stod(argv[10]);
        if (!(factor >= 0 && factor <= 1)) throw std::runtime_error("invalid CDEF strength scale");
        for (int i = 0; i < (1 << fp.cdef_bits); ++i) {
            fp.cdef_y_pri[i] = std::lround(fp.cdef_y_pri[i] * factor);
            const auto secondary = std::lround(fp.cdef_y_sec[i] * factor);
            fp.cdef_y_sec[i] = secondary == 3 ? 2 : secondary;
        }
    }

    Stream stream;
    DeviceBuffer<av1g_block> blocks;
    DeviceBuffer<uint8_t> scratch, planes[3], cdef[3], source[3], final[3];
    blocks.allocate(rec.n_blocks);
    blocks.upload(rec.blocks, stream);
    scratch.allocate(av1g_gpu_pf_scratch_size(&fp));
    av1g_pf_frame pf{};
    check((cudaError_t)av1g_gpu_pf_prepare(&fp, blocks.ptr, rec.n_blocks, scratch.ptr, &pf, stream), "prepare filters");
    int stride[3]{}, w[3]{}, h[3]{}, sub_y[3]{};
    uint8_t *filtered[3]{};
    size_t offset = 0;
    for (int p = 0; p < count; ++p) {
        const int sub_x = p ? av1g_ssx(&fp) : 0;
        sub_y[p] = p ? av1g_ssy(&fp) : 0;
        w[p] = (fp.width + sub_x) >> sub_x;
        h[p] = (fp.height + sub_y[p]) >> sub_y[p];
        stride[p] = before.o.recon_w[p];
        const size_t pre_bytes = size_t(stride[p]) * before.o.recon_h[p] * bps;
        planes[p].allocate(pre_bytes);
        planes[p].upload(before.o.recon[p], stream);
        cdef[p].allocate(pre_bytes);
        pf.plane[p] = planes[p].ptr;
        pf.stride[p] = stride[p];
        filtered[p] = cdef[p].ptr;
        const size_t visible = size_t(w[p]) * h[p] * bps;
        if (offset + visible > original.size()) throw std::runtime_error("short original");
        source[p].allocate(visible);
        source[p].upload(original.data() + offset, stream);
        offset += visible;
    }
    if (offset != original.size()) throw std::runtime_error("trailing source data");
    check((cudaError_t)av1g_gpu_deblock(&pf, stream), "deblock");
    if (fp.enable_cdef) {
        check((cudaError_t)av1g_gpu_cdef_dir(&pf, stream), "CDEF directions");
        check((cudaError_t)av1g_gpu_cdef(&pf, filtered, stride, stream), "CDEF");
    } else {
        for (int p = 0; p < count; ++p)
            filtered[p] = planes[p].ptr;
    }

    Bytes restored;
    restored.reserve(original.size());
    int active[3]{}, total[3]{};
    for (int p = 0; p < count; ++p) {
        uint8_t *output = filtered[p];
        int output_stride = stride[p];
        if ((mask | sgr_mask) & (1 << p)) {
            const int size = map.unit_size >> (p ? map.chroma_shift : 0);
            const av1g::RestorationPlane plane{source[p].ptr, planes[p].ptr, filtered[p],
                w[p], h[p], w[p], stride[p], stride[p], size, 64 >> sub_y[p], 8 >> sub_y[p], bd, p != 0};
            final[p].allocate(size_t(w[p]) * h[p] * bps);
            // Negative scale exercises a deterministic mixture of on/off units
            // with legal taps or projection sets, independent of the search.
            if (sgr_mask & (1 << p)) {
                auto &params = map.sgr[p];
                if (rate_scale < 0) {
                    const int cols = av1g::restoration_unit_count(w[p], size);
                    const int rows = av1g::restoration_unit_count(h[p], size);
                    params.resize(cols * rows);
                    for (size_t i = 0; i < params.size(); ++i) {
                        auto &u = params[i];
                        u.set = (i + p * 5) % 16;
                        u.enabled = i % 7 != 5;
                        u.weight[0] = int((i * 19) % 128) - 96;
                        u.weight[1] = int((i * 47) % 128) - 32;
                    }
                }
                check(av1g::sgr_plane(plane, rate_scale < 0 ? -1 : bit_cost, params, final[p].ptr, w[p], stream),
                      "SGR");
                total[p] = params.size();
                active[p] = std::count_if(params.begin(), params.end(), [](const auto &u) { return u.enabled; });
                if (!active[p]) params.clear();
            } else {
                if (rate_scale < 0) {
                    const int cols = av1g::restoration_unit_count(w[p], size), rows = av1g::restoration_unit_count(h[p], size);
                    map.wiener[p].resize(cols * rows);
                    for (size_t k = 0; k < map.wiener[p].size(); ++k) {
                        auto &u = map.wiener[p][k];
                        u.enabled = (k % 5 != 3);
                        u.taps = {{int8_t(p ? 0 : int(k % 9) - 4), int8_t(int(k % 13) - 6), int8_t(14 + k % 9)},
                                  {int8_t(p ? 0 : 1 + k % 4), int8_t((int)(k % 13) - 10), int8_t(2 + k % 15)}};
                    }
                }
                check(av1g::wiener_plane(plane, rate_scale < 0 ? -1 : bit_cost, map.wiener[p], final[p].ptr, w[p], stream),
                      "Wiener");
                total[p] = map.wiener[p].size();
                active[p] = std::count_if(map.wiener[p].begin(), map.wiener[p].end(), [](const auto &u) {return u.enabled;});
                if (!active[p]) map.wiener[p].clear();
            }
            output = final[p].ptr;
            output_stride = w[p];
        }
        const auto off = restored.size();
        restored.resize(off + size_t(w[p]) * h[p] * bps);
        check(cudaMemcpy2DAsync(restored.data() + off, w[p] * bps, output, output_stride * bps,
                                w[p] * bps, h[p], cudaMemcpyDeviceToHost, stream), "download restored plane");
        check(cudaStreamSynchronize(stream), "wait for reconstruction");
    }
    if (av1g::encode_with_restoration(&rec, map, &after.o)) throw std::runtime_error(after.o.error);
    uint8_t *data = nullptr;
    size_t size = 0;
    if (av1g_mux_avif(after.o.obu, after.o.obu_size, fp.width, fp.height, &data, &size))
        throw std::runtime_error("invalid AV1 sequence header");
    const std::unique_ptr<uint8_t, decltype(&std::free)> container(data, std::free);
    save(argv[3], container.get(), size);
    save(argv[4], restored.data(), restored.size());
    std::printf("{\"selected\":[%d,%d,%d],\"units\":[%d,%d,%d],\"obu_bytes\":%zu,\"avif_bytes\":%zu}\n",
                active[0], active[1], active[2], total[0], total[1], total[2], after.o.obu_size, size);
    return 0;
} catch (const std::exception &e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
