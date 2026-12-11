"""Compare exact RGB8 lossless and exercise original transparent illustrations."""
import argparse
import csv
import hashlib
import json
import math
from pathlib import Path
import tempfile

import numpy as np
from PIL import Image

from benchmark import decode, normalized_payload, run


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("manifest", "archive", "aomenc", "avifdec", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--illustrations", type=Path)
    args = parser.parse_args()
    with args.manifest.open(newline="") as manifest:
        sources = [(r["id"], r["tag"], args.manifest.parent / r["path"], False) for r in csv.DictReader(manifest)]
    if args.illustrations:
        with Path(__file__).with_name("illustrations.csv").open(newline="") as manifest:
            for row in csv.DictReader(manifest):
                filename = args.illustrations / row["file"]
                if hashlib.sha256(filename.read_bytes()).hexdigest() != row["sha256"]:
                    raise ValueError(f"illustration checksum: {filename}")
                sources.append((row["image_id"], "original-rgba", filename, True))
    rows = []
    with tempfile.TemporaryDirectory() as directory:
        folder = Path(directory)
        for identifier, tag, source, rgba in sources:
            with Image.open(source) as im:
                pixels = np.array(im.convert("RGBA" if rgba else "RGB"))
            h, w = pixels.shape[:2]
            gbr = np.ascontiguousarray(pixels[:, :, [1, 2, 0]].transpose(2, 0, 1))
            file, color, anchor = folder/"out.avif", folder/"color.obu", folder/"aom.obu"
            file.unlink(missing_ok=True)
            color.unlink(missing_ok=True)
            run([args.archive, "--png", source, "--lossless", "--verify", "--output", file, "--obu", color])
            y4m = folder/"in.y4m"
            y4m.write_bytes(f"YUV4MPEG2 W{w} H{h} F1:1 Ip A1:1 C444 XCOLORRANGE=FULL\nFRAME\n".encode() + gbr.tobytes())
            run([args.aomenc, "--quiet", "--obu", "--usage=2", "--limit=1", "--lag-in-frames=0",
                 "--end-usage=q", "--cpu-used=0", "--threads=1", "--profile=1", "--lossless=1",
                 "--cq-level=0", "--tune=psnr", "--deltaq-mode=0", "--enable-chroma-deltaq=0", "--enable-qm=0",
                 "--color-primaries=bt709", "--transfer-characteristics=srgb", "--matrix-coefficients=identity",
                 "-o", anchor, y4m])
            elementary = folder/"primary.obu"
            elementary.write_bytes(b"\x12\x00" + normalized_payload(color))
            for stream in (elementary, anchor):
                for decoder in ("libdav1d", "libaom-av1"):
                    if not np.array_equal(decode(stream, w, h, decoder), gbr):
                        raise ValueError(f"{identifier}: {stream.name} / {decoder} differs from RGB input")
            if rgba:
                png = folder/"decode.png"
                run([args.avifdec, "--codec", "dav1d", file, png])
                with Image.open(png) as im:
                    if not np.array_equal(np.array(im.convert("RGBA")), pixels):
                        raise ValueError(f"{identifier}: RGBA round trip")
                png.unlink()
            rows.append(dict(image=identifier, tag=tag, width=w, height=h,
                             source_pixels_sha256=hashlib.sha256(pixels).hexdigest(),
                             cuda_color_bytes=len(normalized_payload(color)), aom0_color_bytes=len(normalized_payload(anchor)),
                             cuda_avif_bytes=file.stat().st_size))
    main_set = [r for r in rows if r["tag"] != "original-rgba"]
    log_ratio = sum(math.log(r["cuda_color_bytes"] / r["aom0_color_bytes"]) for r in main_set) / len(main_set)
    result = dict(corpus_images=len(main_set), color_geomean_percent=100 * math.expm1(log_ratio), points=rows)
    args.out.write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
