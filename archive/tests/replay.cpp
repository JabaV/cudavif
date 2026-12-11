#include "av1g/av1g.h"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>

int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    std::ifstream in(argv[1], std::ios::binary);
    if (!in)
        return 2;
    std::vector<uint8_t> source{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    av1g_parsed *parsed = nullptr;
    int status = av1g_parse(source.data(), source.size(), &parsed);
    if (status != AV1G_OK) {
        std::fprintf(stderr, "%s\n", parsed ? parsed->error : "allocation failed");
        av1g_parsed_free(parsed);
        return 1;
    }
    av1g_output out{};
    av1g_encode_opts opts{0, static_cast<int32_t>(parsed->seq_level_idx)};
    status = av1g_encode(&parsed->rec, &opts, &out);
    bool same =
        status == AV1G_OK && source.size() == out.obu_size && std::equal(source.begin(), source.end(), out.obu);
    if (!same)
        std::fprintf(stderr, "decision replay differs: %s\n", out.error);
    av1g_output_free(&out);
    av1g_parsed_free(parsed);
    return same ? 0 : 1;
}
