"""Run resumable still-picture RD measurements from a frozen full-image manifest."""
import argparse
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor
import csv
import fcntl
import hashlib
import json
import math
from pathlib import Path
import re
import subprocess
import sys

from PIL import Image
import numpy as np

from benchmark import bd_rate


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def atomic_text(path, content):
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(content)
    tmp.replace(path)


def points_from(path):
    if path.exists():
        for line in path.read_text().splitlines(keepends=True):
            if line.endswith("\n"):
                yield json.loads(line)


def summarize(rows, all_points):
    groups = defaultdict(list)
    for row, points in zip(rows, all_points, strict=True):
        anchors = [p | {"negative_butteraugli": -p["butteraugli"]} for p in points if p["codec"] == "aom0"]
        cuda = [p | {"negative_butteraugli": -p["butteraugli"]} for p in points if p["codec"] == "cuda"]
        if len({p["source_planes_sha256"] for p in anchors + cuda}) != 1:
            raise ValueError(f"Source planes differ for {row['id']}")
        comparison = {metric: bd_rate(anchors, cuda, metric, "avif")
                      for metric in ("ssimulacra2", "negative_butteraugli")}
        band, shape = row["mp_band"], row["aspect"]
        for key in ("all", f"mp:{band}", f"aspect:{shape}", f"mp:{band}/aspect:{shape}"):
            groups[key].append(comparison)
    output = {}
    for key, images in sorted(groups.items()):
        metrics = {}
        for metric in ("ssimulacra2", "negative_butteraugli"):
            differences = [math.log1p(row[metric]["percent"] / 100) for row in images if row[metric]]
            result = dict(images=len(images), comparable=len(differences))
            if differences:
                generator = np.random.default_rng(494139)
                sample = generator.choice(differences, size=(2000, len(differences))).mean(axis=1)
                result.update(percent=100 * math.expm1(np.mean(differences)),
                              ci95=(100 * np.expm1(np.quantile(sample, [.025, .975]))).tolist())
            metrics[metric] = result
        output[key] = metrics
    return output


def measure_frame(row, args, options):
    ident = row["id"]
    frame = args.out / "images" / ident
    frame.mkdir(parents=True, exist_ok=True)
    source = args.manifest.parent / row["path"]
    points = frame / "points.jsonl"
    cache = frame / "cached-aom.jsonl"
    mini_manifest = frame / "input.csv"
    with Image.open(source) as image:
        actual = hashlib.sha256(image.tobytes()).hexdigest()
        if actual != row["pixels_sha256"] or image.size != (int(row["width"]), int(row["height"])):
            raise ValueError(f"Frozen pixels or dimensions changed for {ident}")
    expected = {("aom0", q) for q in args.qualities}
    if args.encoder:
        expected |= {("cuda", q) for q in args.qualities}
    previous = {}
    paths = [cache, points]
    if args.anchor_dir:
        paths.insert(0, args.anchor_dir / "images" / ident / "points.jsonl")
    for path in paths:
        for value in points_from(path):
            key = value["codec"], value["q"]
            if value["image"] == ident and key in expected:
                previous[key] = value
    if set(previous) == expected:
        return list(previous.values())
    anchor_points = [value for key, value in previous.items() if key[0] == "aom0"]
    atomic_text(cache, "".join(json.dumps(value) + "\n" for value in anchor_points))
    with mini_manifest.open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=("id", "path", "split", "tag"))
        writer.writeheader()
        writer.writerow(dict(id=ident, path=str(source), split=row["split"], tag=row["tag"]))
    cmd = [sys.executable, Path(__file__).with_name("benchmark.py"), "--manifest", mini_manifest,
           "--out", frame, "--cached-aom", cache, *options]
    with (frame / "run.log").open("a") as log:
        subprocess.run([str(arg) for arg in cmd], stdout=log, stderr=log, check=True)
    complete = list(points_from(points))
    if {(value["codec"], value["q"]) for value in complete} != expected:
        raise ValueError(f"Missing RD points for {ident}")
    print(ident, len(complete), flush=True)
    return complete


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("manifest", "out", "aomenc", "metric", "butteraugli", "mux"):
        parser.add_argument("--" + flag, type=lambda value: Path(value).resolve(), required=True)
    parser.add_argument("--encoder", type=lambda value: Path(value).resolve())
    parser.add_argument("--anchor-dir", type=lambda value: Path(value).resolve(),
                        help="reuse points from an identical libaom speed-0 campaign")
    parser.add_argument("--jobs", type=int, default=3)
    parser.add_argument("--limit", type=int, default=0)
    parser.add_argument("--q", default="4,8,12,16,20,24")
    args = parser.parse_args()
    args.qualities = tuple(int(q) for q in args.q.split(","))
    if args.jobs < 1 or args.limit < 0 or not all(1 <= q <= 63 for q in args.qualities):
        parser.error("invalid jobs, limit or CQ levels")
    if len(set(args.qualities)) != len(args.qualities):
        parser.error("CQ levels must be distinct")
    if args.encoder and args.jobs != 1:
        parser.error("run GPU comparison with --jobs 1")
    if args.anchor_dir and not args.encoder:
        parser.error("--anchor-dir requires --encoder")
    with args.manifest.open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    if not rows or len({row["id"] for row in rows}) != len(rows):
        parser.error("manifest must contain distinct images")
    if not all(re.fullmatch("[a-f0-9]{20}", row["id"]) for row in rows):
        parser.error("expected a manifest generated by prepare_full_holdout.py")
    args.out.mkdir(parents=True, exist_ok=True)
    options = ["--cpu-used", "0", "--threads", "1", "--q", args.q, "--aomenc", args.aomenc,
               "--mux", args.mux, "--metric", args.metric, "--butteraugli", args.butteraugli]
    options.extend(["--archive", args.encoder] if args.encoder else ["--only-aom"])
    config = dict(cq=list(args.qualities), cpu_used=0, threads=1,
                  hashes={key: digest(getattr(args, key)) for key in
                          ("manifest", "aomenc", "mux", "metric", "butteraugli", "encoder")
                          if getattr(args, key) is not None},
                  benchmark_sha256=digest(Path(__file__).with_name("benchmark.py")))
    if args.anchor_dir:
        reference = json.loads((args.anchor_dir / "recipe.json").read_text())
        baseline = config | {"hashes": {k: v for k, v in config["hashes"].items() if k != "encoder"}}
        if reference != baseline:
            raise SystemExit("Anchor recipe differs from this campaign.")
    with (args.out / ".lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        recipe = args.out / "recipe.json"
        if recipe.exists() and json.loads(recipe.read_text()) != config:
            raise SystemExit("Recipe has changed. Use a new output directory.")
        atomic_text(recipe, json.dumps(config, indent=2) + "\n")
        work = rows[:args.limit] if args.limit else rows
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            all_points = list(pool.map(lambda row: measure_frame(row, args, options), work))
        atomic_text(args.out / "points.jsonl", "".join(json.dumps(point) + "\n"
                                                     for image in all_points for point in image))
        if args.encoder:
            summary = summarize(work, all_points)
            atomic_text(args.out / "bd-rate.json", json.dumps(summary, indent=2) + "\n")
        print(f"Complete {len(all_points)}/{len(rows)} images", flush=True)


if __name__ == "__main__":
    main()
