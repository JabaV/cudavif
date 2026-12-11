#include "avif/internal.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <vector>

extern "C" avifResult avifArchiveWrite(const avifImage *, avifROData, avifROData, avifRWData *);

// Package an independently encoded still color sample under the exact same
// metadata and writer policy as the archive CLI's raw, single-image input.
int main(int argc, char **argv) {
    if (argc != 3) {
        std::cerr << "usage: archive-mux-sample color.obu output.avif\n";
        return 2;
    }
    std::ifstream source(argv[1], std::ios::binary);
    if (!source)
        return 1;
    const std::vector<uint8_t> data{std::istreambuf_iterator<char>(source), {}};
    const size_t prefix = data.size() >= 2 && data[0] == 0x12 && data[1] == 0 ? 2 : 0;
    if (data.size() == prefix)
        return 1;
    const avifROData sample{data.data() + prefix, data.size() - prefix};
    avifSequenceHeader h{};
    if (!avifSequenceHeaderParse(&h, &sample, AVIF_CODEC_TYPE_AV1) || !h.reduced_still_picture_header)
        return 1;
    std::unique_ptr<avifImage, decltype(&avifImageDestroy)> descriptor(
        avifImageCreate(h.maxWidth, h.maxHeight, h.bitDepth, h.yuvFormat), avifImageDestroy);
    if (!descriptor || avifImageAllocatePlanes(descriptor.get(), AVIF_PLANES_YUV) != AVIF_RESULT_OK)
        return 1;
    descriptor->colorPrimaries = h.colorPrimaries;
    descriptor->transferCharacteristics = h.transferCharacteristics;
    descriptor->matrixCoefficients = h.matrixCoefficients;
    descriptor->yuvRange = h.range;
    descriptor->yuvChromaSamplePosition = h.chromaSamplePosition;
    avifRWData avif{};
    const avifResult result = avifArchiveWrite(descriptor.get(), sample, {}, &avif);
    if (result != AVIF_RESULT_OK) {
        std::cerr << avifResultToString(result) << '\n';
        return 1;
    }
    std::ofstream file(argv[2], std::ios::binary);
    file.write(reinterpret_cast<const char *>(avif.data), static_cast<std::streamsize>(avif.size));
    file.close();
    avifRWDataFree(&avif);
    return file ? 0 : 1;
}
