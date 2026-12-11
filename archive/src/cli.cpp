#include "encode_stream.h"
#include "avifpng.h"
#include <boost/json/src.hpp>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <charconv>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <unistd.h>

namespace fs = std::filesystem;
namespace json = boost::json;
using namespace archive_av1;
namespace {
using Image = std::unique_ptr<avifImage, decltype(&avifImageDestroy)>;
using Bytes = std::vector<uint8_t>;
struct Args {
    Options opts;
    fs::path png, raw, alpha, out, manifest, obu, recon, icc, exif, xmp;
    int width = 0, height = 0, depth = 0, cp = 1, tc = 13, mc = 6, chroma = 0, max_cll = 0, max_pall = 0;
    avifPixelFormat fmt = AVIF_PIXEL_FORMAT_YUV444;
    avifRange range = AVIF_RANGE_FULL;
    bool cicp_set = false, fmt_set = false, premult = false;
};
int number(const std::string &s, int lo, int hi) {
    int value;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (ec != std::errc() || end != s.data() + s.size() || value < lo || value > hi)
        throw std::invalid_argument("invalid number: " + s);
    return value;
}
std::vector<int> tuple(const std::string &s, char sep, int count, int hi) {
    std::vector<int> v;
    size_t pos = 0;
    while (true) {
        auto end = s.find(sep, pos);
        v.push_back(number(s.substr(pos, end - pos), 0, hi));
        if (end == std::string::npos)
            break;
        pos = end + 1;
    }
    if (int(v.size()) != count)
        throw std::invalid_argument("invalid tuple: " + s);
    return v;
}
void help() {
    std::cout
        << "avif-archive (--png INPUT | --raw PLANES --size WxH | --manifest JOBS.json) [--output OUT.avif]\n"
           "  --engine full|fixed8-cuda|fixed8-reference  --qindex 0..255  --lossless\n"
           "  --format 444|420|400  --depth 8|10|12  --range full|limited  --cicp P/T/M\n"
           "  --chroma-position 0|1|2  --alpha PLANE  --premultiplied  --clli MAXCLL/MAXFALL\n"
           "  --icc FILE  --exif FILE  --xmp FILE  --batch 1..65535  --writers N  --finalists 1|2  --device N\n"
           "  --output-batch 0..65535  --output-batch-mib N (default 64; 0 uses only image count)\n"
           "  --verify  --obu FILE  --dump-recon FILE\n"
           "Raw planes are tightly packed Y,U,V, high-depth unsigned little-endian. Alpha is lossless.\n"
           "OBU export contains the color sample. Reconstruction contains cropped Y,U,V,A in that order.\n";
}
Args parse(int argc, char **argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        if (k == "--help") {
            help();
            std::exit(0);
        }
        if (k == "--lossless") {
            a.opts.qindex = 0;
            continue;
        }
        if (k == "--verify") {
            a.opts.verify_reconstruction = true;
            continue;
        }
        if (k == "--premultiplied") {
            a.premult = true;
            continue;
        }
        if (i + 1 == argc)
            throw std::invalid_argument("missing argument for " + k);
        std::string v = argv[++i];
        if (k == "--png")
            a.png = v;
        else if (k == "--raw")
            a.raw = v;
        else if (k == "--output")
            a.out = v;
        else if (k == "--alpha")
            a.alpha = v;
        else if (k == "--icc")
            a.icc = v;
        else if (k == "--exif")
            a.exif = v;
        else if (k == "--xmp")
            a.xmp = v;
        else if (k == "--manifest")
            a.manifest = v;
        else if (k == "--obu") {
            a.obu = v;
            a.opts.return_obu = true;
        } else if (k == "--dump-recon") {
            a.recon = v;
            a.opts.verify_reconstruction = true;
        } else if (k == "--qindex")
            a.opts.qindex = number(v, 0, 255);
        else if (k == "--batch")
            a.opts.max_batch = number(v, 1, 65535);
        else if (k == "--output-batch")
            a.opts.output_pool_images = number(v, 0, 65535);
        else if (k == "--output-batch-mib")
            a.opts.output_pool_byte_threshold = uint64_t(number(v, 0, std::numeric_limits<int>::max())) << 20;
        else if (k == "--finalists")
            a.opts.finalists = number(v, 1, 2);
        else if (k == "--writers")
            a.opts.writer_threads = number(v, 1, 64);
        else if (k == "--device")
            a.opts.device = number(v, 0, 32767);
        else if (k == "--depth") {
            a.depth = number(v, 8, 12);
            if (a.depth % 2)
                throw std::invalid_argument("invalid depth");
        } else if (k == "--chroma-position")
            a.chroma = number(v, 0, 2);
        else if (k == "--size") {
            auto n = tuple(v, 'x', 2, 65536);
            a.width = n[0];
            a.height = n[1];
        } else if (k == "--cicp") {
            auto n = tuple(v, '/', 3, 255);
            a.cp = n[0];
            a.tc = n[1];
            a.mc = n[2];
            a.cicp_set = true;
        } else if (k == "--clli") {
            auto n = tuple(v, '/', 2, 65535);
            a.max_cll = n[0];
            a.max_pall = n[1];
        } else if (k == "--range" && v == "full")
            a.range = AVIF_RANGE_FULL;
        else if (k == "--range" && v == "limited")
            a.range = AVIF_RANGE_LIMITED;
        else if (k == "--format" && v == "444") {
            a.fmt = AVIF_PIXEL_FORMAT_YUV444;
            a.fmt_set = true;
        } else if (k == "--format" && v == "420") {
            a.fmt = AVIF_PIXEL_FORMAT_YUV420;
            a.fmt_set = true;
        } else if (k == "--format" && v == "400") {
            a.fmt = AVIF_PIXEL_FORMAT_YUV400;
            a.fmt_set = true;
        } else if (k == "--engine" && v == "full")
            a.opts.search = Search::full;
        else if (k == "--engine" && v == "fixed8-cuda")
            a.opts.search = Search::fixed8_cuda;
        else if (k == "--engine" && v == "fixed8-reference")
            a.opts.search = Search::fixed8_reference;
        else
            throw std::invalid_argument("unknown option or value: " + k + " " + v);
    }
    if (int(!a.raw.empty()) + int(!a.png.empty()) + int(!a.manifest.empty()) != 1)
        throw std::invalid_argument("select exactly one input");
    if (a.manifest.empty() == a.out.empty())
        throw std::invalid_argument("single-image input requires --output");
    if (!a.manifest.empty() && (!a.obu.empty() || !a.recon.empty()))
        throw std::invalid_argument("debug files are single-image options");
    std::set<fs::path> outputs;
    for (const auto &path : {a.out, a.obu, a.recon})
        if (!path.empty() && !outputs.insert(fs::weakly_canonical(path)).second)
            throw std::invalid_argument("output paths must be distinct");
    if (a.raw.empty() && (!a.alpha.empty() || a.premult))
        throw std::invalid_argument("external alpha requires raw input");
    return a;
}
Bytes read_file(const fs::path &p, size_t limit) {
    auto n = fs::file_size(p);
    if (n > limit)
        throw std::invalid_argument("file size exceeds input limit: " + p.string());
    std::ifstream file(p, std::ios::binary);
    Bytes b(n);
    if (!file.read(reinterpret_cast<char *>(b.data()), b.size()))
        throw std::runtime_error("cannot read " + p.string());
    return b;
}
void require(avifResult r) {
    if (r != AVIF_RESULT_OK)
        throw std::runtime_error(avifResultToString(r));
}
void read_planes(const fs::path &path, avifImage &im, bool alpha) {
    std::ifstream f(path, std::ios::binary);
    if (!f)
        throw std::runtime_error("cannot open " + path.string());
    int count = alpha || im.yuvFormat == AVIF_PIXEL_FORMAT_YUV400 ? 1 : 3;
    for (int p = 0; p < count; ++p) {
        int sub = p && im.yuvFormat == AVIF_PIXEL_FORMAT_YUV420;
        unsigned h = (im.height + sub) >> sub;
        size_t bytes = ((im.width + sub) >> sub) * (im.depth > 8 ? 2 : 1);
        uint8_t *dst = alpha ? im.alphaPlane : im.yuvPlanes[p];
        size_t pitch = alpha ? im.alphaRowBytes : im.yuvRowBytes[p];
        for (unsigned y = 0; y < h; ++y)
            if (!f.read(reinterpret_cast<char *>(dst + y * pitch), bytes))
                throw std::runtime_error("truncated plane: " + path.string());
    }
    if (f.peek() != std::ifstream::traits_type::eof())
        throw std::runtime_error("trailing bytes: " + path.string());
}
Image load(const Args &a, const fs::path &input) {
    Image im(avifImageCreateEmpty(), avifImageDestroy);
    if (!im)
        throw std::bad_alloc();
    bool raw = !a.raw.empty(), rgb_lossless = !raw && a.opts.qindex == 0;
    im->yuvRange = a.range;
    im->colorPrimaries = a.cp;
    im->transferCharacteristics = a.tc;
    im->matrixCoefficients = rgb_lossless && !a.cicp_set ? 0 : a.mc;
    im->yuvChromaSamplePosition = static_cast<avifChromaSamplePosition>(a.chroma);
    if (raw) {
        if (!a.width || !a.height || uint64_t(a.width) * a.height > AVIF_DEFAULT_IMAGE_SIZE_LIMIT)
            throw std::invalid_argument("raw input needs a supported --size");
        im->width = a.width;
        im->height = a.height;
        im->depth = a.depth ? a.depth : 8;
        im->yuvFormat = a.fmt;
        im->alphaPremultiplied = a.premult;
        if (a.premult && a.alpha.empty())
            throw std::invalid_argument("premultiplied input requires an alpha plane");
        require(avifImageAllocatePlanes(im.get(), a.alpha.empty() ? AVIF_PLANES_YUV : AVIF_PLANES_ALL));
        read_planes(input, *im, false);
        if (!a.alpha.empty())
            read_planes(a.alpha, *im, true);
    } else {
        std::array<unsigned char, 26> header{};
        std::ifstream png(input, std::ios::binary);
        if (!png.read(reinterpret_cast<char *>(header.data()), header.size()))
            throw std::runtime_error("truncated PNG header");
        const bool gray = header[25] == 0 || header[25] == 4;
        const auto fmt = gray && !a.fmt_set ? AVIF_PIXEL_FORMAT_YUV400 : a.fmt;
        const bool mono = gray && fmt == AVIF_PIXEL_FORMAT_YUV400;
        if (mono && !a.cicp_set)
            im->matrixCoefficients = 6;
        if (rgb_lossless && header[24] > 12)
            throw std::invalid_argument("16-bit PNG exceeds AV1 lossless precision");
        if (rgb_lossless && (a.range != AVIF_RANGE_FULL ||
                             (!mono && (im->matrixCoefficients != 0 || fmt != AVIF_PIXEL_FORMAT_YUV444))))
            throw std::invalid_argument("lossless RGB PNG requires full-range identity 444");
        unsigned source_depth = 0;
        if (!avifPNGRead(input.c_str(), im.get(), fmt, a.depth, AVIF_CHROMA_DOWNSAMPLING_AUTOMATIC, AVIF_FALSE,
                         AVIF_FALSE, AVIF_FALSE, AVIF_DEFAULT_IMAGE_SIZE_LIMIT, &source_depth))
            throw std::runtime_error("PNG decode failed: " + input.string());
        if (rgb_lossless && source_depth > im->depth)
            throw std::invalid_argument("source precision exceeds AV1 lossless depth");
        if (a.cicp_set && (im->colorPrimaries != a.cp || im->transferCharacteristics != a.tc))
            throw std::invalid_argument("PNG color metadata conflicts with requested CICP");
    }
    if (!a.icc.empty()) {
        auto b = read_file(a.icc, 64u << 20);
        require(avifImageSetProfileICC(im.get(), b.data(), b.size()));
    }
    if (!a.exif.empty()) {
        auto b = read_file(a.exif, 64u << 20);
        require(avifImageSetMetadataExif(im.get(), b.data(), b.size()));
    }
    if (!a.xmp.empty()) {
        auto b = read_file(a.xmp, 64u << 20);
        require(avifImageSetMetadataXMP(im.get(), b.data(), b.size()));
    }
    if (a.max_cll || a.max_pall)
        im->clli = {uint16_t(a.max_cll), uint16_t(a.max_pall)};
    return im;
}
// Publish a complete file without replacing an existing result, even with concurrent callers.
void save(const fs::path &path, avifROData bytes) {
    if (!path.parent_path().empty())
        fs::create_directories(path.parent_path());
    auto tmp = path.string() + ".tmp.XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0)
        throw std::runtime_error("create temporary output: " + std::string(std::strerror(errno)));
    try {
        size_t offset = 0;
        while (offset < bytes.size) {
            auto n = ::write(fd, bytes.data + offset, bytes.size - offset);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                throw std::runtime_error("write output: " + std::string(std::strerror(errno)));
            offset += static_cast<size_t>(n);
        }
        const int rc = ::close(fd);
        fd = -1;
        if (rc)
            throw std::runtime_error("close output failed");
        if (::link(tmp.c_str(), path.c_str()))
            throw std::runtime_error("publish " + path.string() + ": " + std::strerror(errno));
        ::unlink(tmp.c_str());
    } catch (...) {
        if (fd >= 0)
            ::close(fd);
        ::unlink(tmp.c_str());
        throw;
    }
}
struct Item {
    int64_t id;
    fs::path input, out;
    int64_t w, h;
    bool raw;
};
std::vector<Item> inputs(const Args &a) {
    if (a.manifest.empty())
        return {{0, a.raw.empty() ? a.png : a.raw, a.out, 0, 0, !a.raw.empty()}};
    const auto data = read_file(a.manifest, 32u << 20);
    auto doc = json::parse(json::string_view(reinterpret_cast<const char *>(data.data()), data.size()));
    std::set<int64_t> ids;
    std::set<fs::path> paths;
    std::vector<Item> items;
    for (auto &job : doc.at("jobs").as_array()) {
        auto &j = job.as_object();
        auto path = [&](const char *k) { return a.manifest.parent_path() / std::string(j.at(k).as_string()); };
        Item it{j.at("id").as_int64(),     path("source"), path("output"), j.at("width").as_int64(),
                j.at("height").as_int64(), false};
        if (auto *kind = j.if_contains("input_format")) {
            if (kind->as_string() == "raw")
                it.raw = true;
            else if (kind->as_string() != "png")
                throw std::invalid_argument("unknown manifest input_format");
        }
        if (it.w <= 0 || it.h <= 0 || it.w > 65536 || it.h > 65536)
            throw std::invalid_argument("invalid manifest dimensions");
        if (!ids.insert(it.id).second || !paths.insert(fs::weakly_canonical(it.out)).second)
            throw std::invalid_argument("duplicate manifest id or output path");
        items.push_back(std::move(it));
    }
    return items;
}
void report(const Item &job, const std::string &error, const StreamResult *r, double batch_ms,
            double completed_ms, size_t disk_batch_jobs) {
    json::object row{{"id", job.id}, {"output", job.out.string()}, {"ok", error.empty()},
                     {"disk_batch_jobs", disk_batch_jobs}};
    if (!error.empty())
        row["error"] = error;
    if (r) {
        auto &t = r->timing;
        row["alternate_sample_mask"] = r->alternate_mask;
        row["batch_end_to_end_ms"] = batch_ms;
        row["batch_completed_ms"] = completed_ms;
        row["bytes"] = r->file().size;
        row["search_batch_ms"] = t.search_ms;
        row["writer_ms"] = t.writer_ms;
        row["mux_ms"] = t.mux_ms;
        row["device_workspace_bytes"] = t.device_bytes;
        row["search_batch_images"] = t.search_batch_images;
        row["output_pool_images"] = t.output_pool_images;
        row["output_pool_bytes"] = t.output_pool_bytes;
        row["analysis_batch_ms"] = t.analysis_ms;
        row["partition_batch_ms"] = t.partition_ms;
        row["recon_batch_ms"] = t.recon_ms;
        row["download_batch_ms"] = t.download_ms;
        row["entropy_batch_ms"] = t.entropy_batch_ms;
    }
    std::cout << json::serialize(row) << '\n';
}
int main_impl(const Args &a) {
    const auto started = std::chrono::steady_clock::now();
    auto jobs = inputs(a);
    struct InputGroup {
        std::chrono::steady_clock::time_point start;
        size_t first;
        std::vector<size_t> ids;
        std::vector<std::string> errors;
    };
    struct LoadedGroup {
        InputGroup info;
        std::vector<Image> images;
    };
    std::deque<InputGroup> groups;
    std::vector<Image> owned;
    std::future<bool> writer;
    bool failed = false;
    size_t pos = 0;
    constexpr uint64_t input_budget = 256u << 20;
    auto load_batch = [&]() -> std::optional<LoadedGroup> {
        if (pos == jobs.size())
            return std::nullopt;

        LoadedGroup loaded{{std::chrono::steady_clock::now(), pos, {}, {}}, {}};
        auto &group = loaded.info;
        const size_t max_jobs = std::min<size_t>(jobs.size() - pos, a.opts.max_batch);
        group.ids.reserve(max_jobs);
        group.errors.reserve(max_jobs);
        loaded.images.reserve(max_jobs);
        uint64_t host_bytes = 0;
        while (pos - group.first < max_jobs) {
            const auto &j = jobs[pos];
            const uint64_t next = uint64_t(j.w) * j.h * 8;
            if (!loaded.images.empty() && host_bytes + next > input_budget)
                break;
            group.errors.emplace_back();
            try {
                if (fs::exists(j.out) || (!a.obu.empty() && fs::exists(a.obu)) ||
                    (!a.recon.empty() && fs::exists(a.recon)))
                    throw std::runtime_error("output exists");
                Args spec = a;
                if (j.raw && !a.manifest.empty()) {
                    spec.raw = j.input;
                    spec.width = j.w;
                    spec.height = j.h;
                }
                auto im = load(spec, j.input);
                if (j.w && (j.w != im->width || j.h != im->height))
                    throw std::runtime_error("manifest and decoded dimensions disagree");
                host_bytes += uint64_t(im->width) * im->height * (im->depth > 8 ? 8 : 4);
                loaded.images.push_back(std::move(im));
                group.ids.push_back(pos);
            } catch (const std::exception &e) {
                group.errors.back() = e.what();
            }
            ++pos;
        }
        return loaded;
    };
    // Keep at most one prepared group ahead of the group in encode_stream.
    const auto launch = jobs.size() > 1 ? std::launch::async | std::launch::deferred : std::launch::deferred;
    auto preload = std::async(launch, load_batch);
    auto load_next = [&](std::vector<const avifImage *> &batch) {
        batch.clear();
        owned.clear();
        auto loaded = preload.get();
        if (!loaded)
            return false;
        preload = std::async(launch, load_batch);
        groups.push_back(std::move(loaded->info));
        owned = std::move(loaded->images);
        for (const auto &image : owned)
            batch.push_back(image.get());
        return true;
    };
    auto wait_writer = [&] {
        if (writer.valid() && writer.get())
            failed = true;
    };
    auto write_group = [&](const InputGroup &group, std::vector<StreamResult> &result, size_t disk_batch_jobs) {
        bool error = false;
        for (size_t i = 0; i < result.size(); ++i) {
            auto &r = result[i];
            const auto &j = jobs[group.ids[i]];
            try {
                if (!r.error.empty())
                    throw std::runtime_error(r.error);
                if (!a.obu.empty())
                    save(a.obu, r.color());
                if (!a.recon.empty()) {
                    Bytes planes;
                    for (auto &p : r.reconstruction)
                        planes.insert(planes.end(), p.begin(), p.end());
                    save(a.recon, {planes.data(), planes.size()});
                }
                save(j.out, r.file());
            } catch (const std::exception &e) {
                r.error = e.what();
                error = true;
            }
        }
        const auto completed = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(completed - group.start).count();
        const double completed_ms = std::chrono::duration<double, std::milli>(completed - started).count();
        size_t i = 0;
        for (size_t j = 0; j < group.errors.size(); ++j) {
            if (!group.errors[j].empty()) {
                report(jobs[group.first + j], group.errors[j], nullptr, 0, 0, disk_batch_jobs);
                error = true;
                continue;
            }
            const auto &r = result[i++];
            report(jobs[group.first + j], r.error, r.error.empty() ? &r : nullptr, ms, completed_ms, disk_batch_jobs);
        }
        return error;
    };
    auto write_ready = [&](ResultGroups &&ready) {
        std::vector<InputGroup> inputs;
        inputs.reserve(ready.size());
        size_t disk_batch_jobs = 0;
        for (size_t i = 0; i < ready.size(); ++i) {
            inputs.push_back(std::move(groups.front()));
            disk_batch_jobs += inputs.back().errors.size();
            groups.pop_front();
        }
        wait_writer();
        auto write = [write_group, inputs = std::move(inputs), ready = std::move(ready), disk_batch_jobs]() mutable {
            bool error = false;
            for (size_t i = 0; i < ready.size(); ++i)
                error |= write_group(inputs[i], ready[i], disk_batch_jobs);
            std::cout.flush();
            return error;
        };
        if (a.opts.output_pool_images)
            writer = std::async(std::launch::async, std::move(write));
        else if (write())
            failed = true;
    };
    encode_stream(a.opts, load_next, write_ready);
    wait_writer();
    return failed ? 1 : 0;
}
} // namespace
int main(int argc, char **argv) {
    try {
        return main_impl(parse(argc, argv));
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 2;
    }
}
