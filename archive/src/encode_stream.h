#pragma once

#include "archive_encoder.h"
#include <functional>
#include <memory>

namespace archive_av1 {
struct PackedAvif {
    virtual ~PackedAvif() = default;
    virtual const uint8_t *data() const = 0;
};

struct StreamResult : Result {
    // Muxed files and exported color samples can share a single batch download.
    std::shared_ptr<const PackedAvif> packed;
    size_t file_start = 0, file_end = 0, color_start = 0;

    bool has_file() const { return packed || !avif.empty(); }

    avifROData file() const {
        return packed ? avifROData{packed->data() + file_start, file_end - file_start}
                      : avifROData{avif.data(), avif.size()};
    }

    avifROData color() const {
        return packed && color_start < file_end ? avifROData{packed->data() + color_start, file_end - color_start}
                                               : avifROData{obu[0].data(), obu[0].size()};
    }
};
using ResultGroups = std::vector<std::vector<StreamResult>>;

// Load at most one input group at a time. Source planes can be released on the
// next load. Each emission contains every successive group now ready for output.
void encode_stream(const Options &options,
                   const std::function<bool(std::vector<const avifImage *> &)> &load,
                   const std::function<void(ResultGroups &&)> &emit);
} // namespace archive_av1
