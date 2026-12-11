// GPU entropy path = av1core GPU entropy (GPU symbolization + od_ec per tile, av1g_gpu::run_batch) +
// OBU assembly here, with av1core's own sequence / frame header writer (av1g::write_headers, internal.h);
// the output is checked byte-for-byte against the CPU writer (av1gpu --check-entropy, tests/decoder_gate.py).
#include "pipeline.h"
#include "gpu_entropy.h"
#include "internal.h"
#include "av1g/av1g.h"
#include "av1g/blockinfo.h"
#include "av1g/levels_gen.h"

#include <algorithm>
#include <cstring>

// Headers for [TD] + sequence header + OBU_FRAME. The caller appends
// each encoded tile, with a little-endian size before every non-final tile.
int gp_obu_header(const av1g_frame_params *fp, const uint64_t *tile_offsets, size_t tile_count, bool td,
                  std::vector<uint8_t> &header, unsigned &tile_size_bytes, std::string &err) {
    av1g::TileInfo tiles;
    if (!av1g::compute_tiles(fp->width, fp->height, fp->tile_cols_log2, fp->tile_rows_log2, tiles)) {
        err = "tiles";
        return -1;
    }
    if (tile_count != tiles.cols * tiles.rows) {
        err = "tile count mismatch";
        return -1;
    }
    uint64_t max_size = 0;
    for (size_t i = 0; i < tile_count; ++i) {
        if (tile_offsets[i + 1] <= tile_offsets[i] || tile_offsets[i + 1] - tile_offsets[i] > UINT32_MAX) {
            err = "invalid compressed tile length";
            return -1;
        }
        if (i + 1 < tile_count)
            max_size = std::max(max_size, tile_offsets[i + 1] - tile_offsets[i] - 1);
    }
    tile_size_bytes = max_size < (1u << 8) ? 1 : max_size < (1u << 16) ? 2 : max_size < (1u << 24) ? 3 : 4;
    tiles.tileSizeBytes = tile_size_bytes;
    const int level = av1g::choose_level(fp->width, fp->height, (int)tile_count, (int)tiles.cols);
    av1g::BitWriter seq, fh;
    av1g::write_headers(fp, tiles, level, seq, fh);
    const uint64_t frame_size = fh.buf.size() + (tile_count > 1) + (tile_count - 1) * tile_size_bytes +
                                tile_offsets[tile_count] - tile_offsets[0];
    header.clear();
    if (td) {
        header.push_back(0x12);
        header.push_back(0x00);
    }
    header.push_back(0x0A);
    av1g::put_leb128(header, seq.buf.size());
    header.insert(header.end(), seq.buf.begin(), seq.buf.end());
    header.push_back(0x32);
    av1g::put_leb128(header, frame_size);
    header.insert(header.end(), fh.buf.begin(), fh.buf.end());
    if (tile_count > 1)
        header.push_back(0);
    return 0;
}

int gp_assemble_obus(const av1g_frame_params *fp, const std::vector<std::vector<uint8_t>> &tileData, bool td,
                     std::vector<uint8_t> &obu, std::string &err) {
    std::vector<uint64_t> offsets{0};
    for (const auto &tile : tileData)
        offsets.push_back(offsets.back() + tile.size());
    unsigned tile_size_bytes;
    if (gp_obu_header(fp, offsets.data(), tileData.size(), td, obu, tile_size_bytes, err))
        return -1;
    for (size_t i = 0; i < tileData.size(); ++i) {
        if (i + 1 < tileData.size()) {
            const uint64_t size = tileData[i].size() - 1;
            for (unsigned k = 0; k < tile_size_bytes; ++k)
                obu.push_back((uint8_t)(size >> (8 * k)));
        }
        obu.insert(obu.end(), tileData[i].begin(), tileData[i].end());
    }
    return 0;
}

int gp_entropy_gpu(std::vector<GpFrameOut *> &frames, const std::vector<const std::vector<uint8_t> *> &icc,
                   std::vector<std::vector<uint8_t>> &obus, std::vector<std::vector<uint8_t>> &avifs, double *gpuMs,
                   std::string &err, const std::vector<GpFrameOut *> *alpha, std::vector<std::vector<uint8_t>> *alphaObus) {
    const size_t n = frames.size();
    // the colour frames, then the alpha frames, in one GPU entropy batch
    std::vector<int> aidx(n, -1);
    std::vector<av1g_decision_record> recs(n);
    for (size_t i = 0; i < n; i++) recs[i] = frames[i]->record();
    for (size_t i = 0; alpha && i < n && i < alpha->size(); i++)
        if ((*alpha)[i]) { aidx[i] = (int)recs.size(); recs.push_back((*alpha)[i]->record()); }
    std::vector<const av1g_decision_record *> rp(recs.size());
    for (size_t i = 0; i < recs.size(); i++) rp[i] = &recs[i];
    av1g_gpu::BatchResult br;
    if (av1g_gpu::run_batch(rp, false, br, err)) return -1;
    if (gpuMs) *gpuMs = br.msUpload + br.msMaps + br.msCount + br.msScan + br.msEmit + br.msEntropy;
    obus.assign(n, {});
    avifs.assign(n, {});
    if (alphaObus) alphaObus->assign(n, {});
    static const std::vector<uint8_t> noIcc;
    for (size_t i = 0; i < n; i++) {
        if (gp_assemble_obus(&frames[i]->fp, br.tileBytes[i], true, obus[i], err)) return -1;
        std::vector<uint8_t> ao;
        if (aidx[i] >= 0 && gp_assemble_obus(&recs[aidx[i]].fp, br.tileBytes[aidx[i]], true, ao, err)) return -1;
        const std::vector<uint8_t> *ic = i < icc.size() && icc[i] ? icc[i] : &noIcc;
        if (gp_mux_avif(frames[i]->fp, obus[i].data() + 2, obus[i].size() - 2, ao.empty() ? nullptr : ao.data() + 2,
                        ao.empty() ? 0 : ao.size() - 2, *ic, frames[i]->orientation, avifs[i], err))
            return -1;
        if (alphaObus) (*alphaObus)[i].swap(ao);
    }
    return 0;
}
