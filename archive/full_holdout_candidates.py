"""Generate batched CUDA RD points independently of the slow libaom anchor."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import nullcontext
import csv
import fcntl
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

import numpy as np
from PIL import Image

from benchmark import block_ssim, decode, planes_from_rgb, rgb_from_planes, run
from full_holdout_bench import atomic_text, digest, points_from, summarize


def chunks(rows, pixel_limit):
    chunk, pixels = [], 0
    for row in rows:
        area = int(row["width"]) * int(row["height"])
        if chunk and (pixels + area > pixel_limit or len(chunk) == 64):
            yield chunk
            chunk, pixels = [], 0
        chunk.append(row)
        pixels += area
    if chunk:
        yield chunk


def prepare(folder, source_dir, rows):
    jobs, digests = [], []
    for i, row in enumerate(rows):
        with Image.open(source_dir / row["path"]) as im:
            w, h = im.size
            if ((w, h) != (int(row["width"]), int(row["height"])) or im.mode != "RGB"
                    or im.info.get("icc_profile")):
                raise ValueError(f"Unexpected format for {row['id']}")
            if hashlib.sha256(im.tobytes()).hexdigest() != row["pixels_sha256"]:
                raise ValueError(f"Input changed for {row['id']}")
            source = planes_from_rgb(np.asarray(im))
        digests.append(hashlib.sha256(source).hexdigest())
        (folder / f"{i}.raw").write_bytes(source.tobytes())
        rgb_from_planes(source).save(folder / f"{i}.png", compress_level=1)
        jobs.append(dict(id=i, source=f"{i}.raw", output=f"{i}.avif", width=w, height=h, input_format="raw"))
    manifest = folder / "jobs.json"
    manifest.write_text(json.dumps(dict(jobs=jobs)))
    return manifest, digests


def score(folder, index, row, source_sha, size, q, args, case):
    avif = folder / f"{index}.avif"
    w, h = int(row["width"]), int(row["height"])
    yuv = decode(avif, w, h)
    if not np.array_equal(yuv, decode(avif, w, h, "libaom-av1")):
        raise ValueError(f"Decoder mismatch for {case}, {row['id']}, {q}")
    recon = folder / f"{index}.decoded.png"
    rgb_from_planes(yuv).save(recon, compress_level=1)
    reference = folder / f"{index}.png"
    similarity = float(run([args.metric, reference, recon])[0])
    butteraugli = float(run([args.butteraugli, reference, recon])[0].split()[0])
    y = np.fromfile(folder / f"{index}.raw", dtype=np.uint8, count=w * h).reshape(h, w)
    actual_size = avif.stat().st_size
    if size != actual_size:
        raise ValueError(f"Size mismatch for {case}, {row['id']}, {q}")
    point = dict(image=row["id"], codec="cuda", case=case, q=q, avif=actual_size, tag=row["tag"],
                 split=row["split"], width=w, height=h, source_planes_sha256=source_sha,
                 ssimulacra2=similarity, butteraugli=butteraugli, ssim_y=block_ssim(y, yuv[0]),
                 avif_sha256=digest(avif), recon_sha256=hashlib.sha256(yuv).hexdigest())
    avif.unlink()
    return point


def encode_case(binary, environment, manifest, q, lock_path):
    cmd = [binary, "--manifest", manifest, "--format", "444", "--batch", "64", "--output-batch", "64",
           "--output-batch-mib", "128", "--qindex", str(4 * q), "--cicp", "1/13/6"]
    base_env = {key: value for key, value in os.environ.items() if not key.startswith("GOAL_")}
    with lock_path.open("a") if lock_path else nullcontext() as lock:
        if lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
        encoded = subprocess.run(cmd, capture_output=True, env=base_env | environment, check=False)
    status = [json.loads(line) for line in encoded.stdout.splitlines()]
    if encoded.returncode or not all(row["ok"] for row in status):
        error = next((row.get("error") for row in status if not row["ok"]), None)
        raise RuntimeError(f"Batch failed at qindex {4 * q}: {error or encoded.stderr.decode()[-2000:]}")
    return status


def run_campaign(rows, args, cases, qualities):
    output_paths = {label: args.out / label for label in cases}
    for path in output_paths.values():
        path.mkdir(exist_ok=True)
    for batch, group in enumerate(chunks(rows, args.chunk_mpix * 1_000_000)):
        with tempfile.TemporaryDirectory(dir=args.out) as temp:
            folder = Path(temp)
            prepared = False
            for label, case in cases.items():
                for q in qualities:
                    output = output_paths[label] / f"{batch:04d}-{q:02d}.jsonl"
                    if output.exists():
                        if [p["image"] for p in points_from(output)] != [r["id"] for r in group]:
                            raise ValueError(f"Unexpected points in {output}")
                        continue
                    if not prepared:
                        manifest, digests = prepare(folder, args.manifest.parent, group)
                        prepared = True
                    sizes = encode_case(case["bin"], case.get("env", {}), manifest, q, args.gpu_lock)
                    if [r["id"] for r in sizes] != list(range(len(group))):
                        raise ValueError(f"Result order changed for {label} at qindex {4 * q}")
                    with ThreadPoolExecutor(args.jobs) as pool:
                        futures = [pool.submit(score, folder, i, row, digests[i], sizes[i]["bytes"],
                                               q, args, label) for i, row in enumerate(group)]
                        result = [future.result() for future in futures]
                    atomic_text(output, "".join(json.dumps(point) + "\n" for point in result))
                    print(label, batch, q, len(result), flush=True)
    results = {}
    for label, path in output_paths.items():
        points = (point for file in sorted(path.glob("[0-9]*.jsonl")) for point in points_from(file))
        records = list(points)
        expected = {(row["id"], q) for row in rows for q in qualities}
        if len(records) != len(expected) or {(p["image"], p["q"]) for p in records} != expected:
            raise ValueError(f"Incomplete or duplicate results for {label}")
        atomic_text(path / "points.jsonl", "".join(json.dumps(point) + "\n" for point in records))
        results[label] = records
    return results


def compare_anchors(rows, args, recipe, candidates, qualities):
    anchor_config = json.loads((args.anchors / "recipe.json").read_text())
    checks = {key: recipe[f"{key}_sha256"] for key in ("manifest", "metric", "butteraugli")}
    if (any(anchor_config["hashes"][key] != sha for key, sha in checks.items())
            or anchor_config["cq"] != qualities or anchor_config["cpu_used"] != 0
            or anchor_config["benchmark_sha256"] != recipe["benchmark_sha256"]):
        raise ValueError("Anchor campaign differs from the candidate recipe")
    matched, reference = [], {}
    for row in rows:
        ident = row["id"]
        path = args.anchors / "images" / ident / "points.jsonl"
        points = [p for p in points_from(path) if p["image"] == ident and p["codec"] == "aom0"]
        if len(points) == len(qualities) and {p["q"] for p in points} == set(qualities):
            matched.append(row)
            reference[ident] = points
    result = dict(images_total=len(rows), anchor_curves_ready=len(matched),
                  anchor_sha256=anchor_config["hashes"]["aomenc"], cases={})
    for label, points in candidates.items():
        by_image = {ident: curve.copy() for ident, curve in reference.items()}
        for point in points:
            if point["image"] in by_image:
                by_image[point["image"]].append(point)
        result["cases"][label] = summarize(matched, [by_image[row["id"]] for row in matched])
    atomic_text(args.out / "matched-bd-rate.json", json.dumps(result, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("manifest", "out", "cases", "metric", "butteraugli"):
        parser.add_argument("--" + flag, type=lambda value: Path(value).resolve(), required=True)
    parser.add_argument("--gpu-lock", type=Path)
    parser.add_argument("--anchors", type=Path, help="summarize any complete matching libaom curves")
    parser.add_argument("--q", default="4,8,12,16,20,24")
    parser.add_argument("--chunk-mpix", type=int, default=64)
    parser.add_argument("--jobs", type=int, default=2)
    args = parser.parse_args()
    qualities = [int(q) for q in args.q.split(",")]
    if args.jobs < 1 or args.chunk_mpix < 8 or len(set(qualities)) != len(qualities) or not all(1 <= q <= 63 for q in qualities):
        parser.error("invalid jobs, chunk size or CQ levels")
    with args.manifest.open(newline="") as f:
        rows = list(csv.DictReader(f))
    if not rows or len({row["id"] for row in rows}) != len(rows):
        parser.error("manifest must contain distinct images")
    cases = json.loads(args.cases.read_text())
    if not cases or not all(label.isascii() and label.replace("-", "").replace("_", "").isalnum() for label in cases):
        parser.error("invalid case names")
    for case in cases.values():
        case["bin"] = str((args.cases.parent / case["bin"]).resolve())
    config = dict(cases=cases, cq=qualities, chunk_mpix=args.chunk_mpix,
                  manifest_sha256=digest(args.manifest), metric_sha256=digest(args.metric),
                  butteraugli_sha256=digest(args.butteraugli),
                  benchmark_sha256=digest(Path(__file__).with_name("benchmark.py")),
                  encoder_sha256={name: digest(Path(case["bin"])) for name, case in cases.items()},
                  rate_table_sha256={name: digest(Path(case["env"]["GOAL_COUNTS"])) for name, case in cases.items()
                                     if case.get("env", {}).get("GOAL_COUNTS")})
    args.out.mkdir(parents=True, exist_ok=True)
    with (args.out / ".lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        recipe = args.out / "recipe.json"
        if recipe.exists() and json.loads(recipe.read_text()) != config:
            raise SystemExit("Recipe has changed. Use a new output directory.")
        atomic_text(recipe, json.dumps(config, indent=2) + "\n")
        results = run_campaign(rows, args, cases, qualities)
        if args.anchors:
            compare_anchors(rows, args, config, results, qualities)


if __name__ == "__main__":
    main()
