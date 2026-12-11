# cudavif

[Русская версия](README.ru.md)

CUDA-accelerated AVIF encoder for batch processing and image archival. The `avif-archive` CLI accepts PNG images and planar RAW input and produces standard AVIF files without using NVENC.

The regular 8/10-bit lossy path performs rate-distortion search, reconstruction and adaptive entropy coding on the GPU. With output pooling enabled, the GPU also assembles the final AVIF files. Native 12-bit refinement and reconstruction verification use CPU stages.

## Performance

| Encoder | Quantization | SSIMULACRA2 ↑ | Butteraugli ↓ | AVIF size (bytes) | Images/s |
|---|---:|---:|---:|---:|---:|
| cudavif `full`, batch 64 | qindex 48 | 88.552 | 1.172 | 179,599 | **24.55–24.80** |
| cudavif `low75` (experimental), batch 64 | qindex 48 | 88.364 | 1.214 | 175,947 | 13.88–14.16 |
| libaom, speed 2 | CQ 14 | 88.497 | 1.127 | 172,750 | 0.582 |
| libaom, speed 0 | CQ 14 | 88.729 | 1.129 | 174,258 | 0.133 |

On this workload, `full` is **42.4× faster than libaom speed 2 and 185.2× faster than speed 0**, with files 3.96% and 3.06% larger, respectively. SSIMULACRA2 scores are close; libaom achieves lower Butteraugli error.

The test used an RTX 5070 Ti (16 GB), a Ryzen 5 1600X and 64 repetitions of one 720×719 image in 8-bit full-range YUV 4:4:4. CUDA used a search batch and output pool of 64 images, a 128 MiB output threshold and verification off. libaom 3.15.3 ran with `--tune=iq` in 12 independent single-threaded CPU processes. Timings include process startup, reading input planes, encoding, muxing and writing files. These speedups are specific to this hardware and workload. [Benchmark settings and raw timings](archive/RESULTS.md#скорость-lossy-при-сопоставимом-качестве)

Other measured workloads:

| Workload | Throughput |
|---|---:|
| Lossy, 512 repetitions of the same 720×719 image, batch 64, output pool 256 | 31.92–31.97 images/s |
| Lossless, 512 repetitions of the same 720×719 image, batch 64, output pool 256 | 94.52 images/s |
| 512 ComfyUI PNGs, 1.01–1.45 MP, with input prefetch | 16.76 images/s (≈18.9 MP/s) |
| 256 photographs, 1.08–7.99 MP, while CPU reference encoding was running | 2.42 images/s (10.97 MP/s) |

### Compression efficiency

BD-rate of complete AVIF files relative to libaom speed 0 at equal SSIMULACRA2 (lower is better):

| Search configuration | 42 control crops | 6 full photographs |
|---|---:|---:|
| Original `full` | +5.75% | +12.62% |
| Chroma selection on reconstructed boundaries | +3.43% | +8.11% |
| Two trees + coefficient refinement + CfL + learned rate model (experimental) | +1.29% | **+6.17%** |
| `low75` (experimental) | **+1.08%** | +6.25% |

Lossless RGB8 encoding reproduced all 42 control images exactly. The geometric mean size of the color AV1 sample was 0.37% smaller than libaom speed 0 on that set.

The lossy archival acceptance criterion has not been met. It requires valid RD curves for all 42 control images, a 95% confidence interval with an upper bound of at most +2%, and a mean BD-rate of at most +5% in every class. The best crop result has a 95% interval of −0.29% to +2.46%. The separate speed criterion requires at least 2× the throughput of the fastest tested libaom speed 2 configuration at comparable quality. Evaluation on the larger 768-image holdout (512 ComfyUI PNGs and 256 photographs) remains incomplete. [Methodology, confidence intervals and comparability](archive/RESULTS.md)

## Features

- Lossy and pixel-exact lossless coding of still images; 8/10/12-bit planar input, YUV400, YUV420 and YUV444.
- RGB/RGBA PNG input, lossless alpha, preservation of RGB values in fully transparent pixels in lossless mode, and HDR signaling via CICP and CLLI.
- ICC, EXIF, XMP and supported mastering display metadata; EXIF-based AVIF orientation.
- Batched GPU encoding, input prefetch, pooled output and asynchronous transfer to pinned host memory.
- A synchronous C++ API and a JSON manifest CLI with per-job results, atomic publication and automatic memory-aware batch sizing.
- Reconstruction checks and independent decoding with libaom and dav1d.

## Build and quick start

Build requirements include Linux x86-64, CMake ≥3.24, Ninja, C++17, a CUDA Toolkit supporting the target SM, Boost ≥1.75 with Boost.JSON headers, libpng, libjpeg, libwebp, `pkg-config` and `patch`. The first build downloads a pinned libavif 1.4.2 revision and applies the local patch. Keep `AV1GPU_RECON_JOBS=1` to limit concurrent reconstruction compilation on a memory-constrained host.

From the repository root (SM 120 example for Blackwell; set the architecture to match your GPU):

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DAV1GPU_ARCHIVE=ON -DAV1GPU_RECON_JOBS=1 -DCMAKE_CUDA_ARCHITECTURES=120-real
cmake --build build --target avif-archive -j2
build/archive/avif-archive --help
```

Encode a PNG in lossy or verified lossless mode:

```sh
build/archive/avif-archive --png photo.png --format 444 --qindex 48 --output photo.avif
build/archive/avif-archive --png drawing.png --lossless --verify --output drawing.avif
```

For batch encoding, create `jobs.json`:

```json
{"jobs":[{"id":7,"source":"in/cat.png","output":"out/cat.avif","width":1921,"height":1081}]}
```

```sh
build/archive/avif-archive --manifest jobs.json --batch 64 --output-batch 512 --output-batch-mib 128 --qindex 48
```

Paths in the manifest are relative to its directory. Existing output files are not overwritten. `--qindex` accepts 0–255; zero selects lossless. The actual search batch may be smaller than requested, depending on available RAM and VRAM.

## Architecture

```mermaid
flowchart TD
    A["PNG / RAW / manifest"] --> B["CPU input preparation"]
    B --> C["CUDA partition and mode search"]
    C --> D["CUDA transform, quantization and reconstruction"]
    D --> E["CUDA filtering and adaptive entropy coding"]
    E --> F["CPU generation of AVIF and OBU headers"]
    E --> G["GPU assembly of AVIF output"]
    F --> G
    G --> H["Pinned host buffer"]
    H --> I["CPU writes AVIF files"]
```

Simplified regular 8/10-bit lossy batch path with pooled output. Intra prediction uses reconstructed neighbors; the encoder schedules superblocks in wavefronts across tiles and images. Rate estimates used during search are distinct from the adaptive CDFs used by the final range coder. Verification and native 12-bit refinement take separate paths.

## Limitations and project status

- Still images only. Animated PNG, gain maps, AVIF grid and YUV422 are not supported.
- AV1 cannot preserve arbitrary full-precision RGB16 losslessly. For native 10/12-bit RGB samples stored in 16-bit words, use planar RAW with identity GBR.
- The `full` engine uses GPU search proposals followed by CPU refinement for native 12-bit encoding. `--verify` and `--finalists 2` use CPU reconstruction checks and disable output pooling.
- The regular encoder supports deblocking and CDEF, but not loop restoration or intra block copy.
- AV1 Main is used for 8/10-bit monochrome and 4:2:0, High for 8/10-bit 4:4:4, and Professional for 12-bit input. Client support depends on the profile; verification uses software decoders.
- Lossless preserves pixels and supported metadata, not the original PNG byte stream or arbitrary PNG chunks. Bitstream reproducibility across different compilers and GPU architectures is not guaranteed.

**Active development is currently paused.** The encoder is functional on the tested configurations. Experimental RD-search variants and the remaining quality and scheduling investigations are documented separately; the archival lossy target has not yet been reached.

## Documentation

| Document | Contents |
|---|---|
| [Build guide (RU)](archive/BUILD.ru.md) | Dependencies, installation, offline builds and compact variant |
| [CLI reference (RU)](archive/CLI.ru.md) | RAW layouts, HDR, manifest, output pooling and metadata |
| [Architecture and API (RU)](archive/ARCHITECTURE.ru.md) | Modules, wavefront scheduling, memory budgeting and integration |
| [Testing (RU)](archive/TESTING.ru.md) | Conformance and reconstruction checks |
| [RESULTS.md (RU)](archive/RESULTS.md) | Performance, RD curves, correctness and experimental methodology |
| [PARTITION_SEARCH.md (RU)](archive/PARTITION_SEARCH.md) | Search and optimization experiments |

## Origins and licensing

Based on av1gpu v0.13.0, commit `177a2a78e13b`. cudavif is distributed under BSD-2-Clause. The repository retains the upstream copyright and third-party notices. [Upstream revision](https://github.com/maddog107/av1gpu/tree/177a2a78e13b1b88461e7fcab5d9925bf587546d) · [License](LICENSE) · [Third-party notices](THIRD_PARTY_NOTICES.md) · [AOMedia Patent License](PATENTS)

[libavif license](archive/LICENSE.libavif) · [Boost license](archive/LICENSE.boost) · [Local libavif patch](archive/cmake/libavif-1.4.2.patch) · [AV1 specification](https://aomediacodec.github.io/av1-spec/) · [AVIF specification](https://aomediacodec.github.io/av1-avif/)
