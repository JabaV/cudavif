"""Freeze full-frame SDR holdouts from local input and public photo metadata."""
import argparse
from collections import Counter, defaultdict, deque
from concurrent.futures import ThreadPoolExecutor
import csv
import hashlib
from html import unescape
from io import BytesIO
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import time
from urllib.error import HTTPError, URLError
from urllib.parse import urlencode, urlparse
from urllib.request import Request, urlopen

import numpy as np
from PIL import Image, ImageCms, ImageOps

ROOT = Path(__file__).resolve().parents[1]
BANDS = (1, 2, 4, 6)
SHAPES = ("landscape", "wide", "portrait", "tall")
SEED = "archive-full-1mp-8mp-v1"
COMMONS_API = "https://commons.wikimedia.org/w/api.php"
COMMONS_CATEGORY = "Category:Featured pictures on Wikimedia Commons"
USER_AGENT = "AVIFArchiveBenchmark/1.0 (local compression research corpus)"
COLUMNS = ("id", "path", "tag", "split", "width", "height", "megapixels", "mp_band",
           "aspect", "source_sha256", "pixels_sha256", "origin", "source_id", "author",
           "title", "license", "source_url", "landing_url")
PHASE = np.cos(np.pi * np.arange(8)[:, None] * (np.arange(32) + 0.5) / 32)
PHASE[0] /= np.sqrt(2)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def rank(key):
    return sha((SEED + ":" + key).encode("utf-8", errors="surrogateescape"))


def resolution(w, h):
    pixels = w * h
    if not 1_000_000 <= pixels <= 8_000_000:
        return None
    if 10 * max(w, h) < 11 * min(w, h):
        return None
    band = max(n for n in BANDS if pixels >= n * 1_000_000)
    extended = 2 * max(w, h) >= 3 * min(w, h)
    return band, ("wide" if extended else "landscape") if w > h else ("tall" if extended else "portrait")


def orientation_size(image):
    w, h = image.size
    return (h, w) if image.getexif().get(274, 1) in (5, 6, 7, 8) else (w, h)


def cosine_hash(rgb):
    canvas = rgb.convert("L").resize((32, 32), Image.Resampling.LANCZOS)
    spectrum = (PHASE @ np.asarray(canvas, dtype=np.float64) @ PHASE.T).reshape(-1)[1:]
    result = 0
    for above in spectrum >= np.median(spectrum):
        result = (result << 1) | int(above)
    return result


def flickr_key(landing):
    match = re.search(r"flickr\.com/photos/[^/]+/(\d+)", landing)
    return match.group(1) if match else ""


def old_inputs():
    ids, hashes, keys, perceptual = set(), set(), set(), []
    fixed = list((ROOT / "bench").glob("*.csv"))
    fixed.extend((ROOT / p for p in ("archive/illustrations.csv", "archive/benchmarks/holdout.csv",
                                    "build-refs/corpus/all.csv", "build-refs/fullframes/full.csv")))
    for archive in fixed:
        if not archive.is_file():
            continue
        with archive.open(newline="") as f:
            for row in csv.DictReader(f):
                ids.update(row[k] for k in ("id", "image_id") if row.get(k))
                hashes.update(row[k] for k in ("sha256", "source_sha256", "pixels_sha256", "content_sha256")
                              if row.get(k))
                key = flickr_key(row.get("landing_url", ""))
                if key:
                    keys.add(key)
    for folder in (ROOT / "bench/images", ROOT / "build-refs/fullframes"):
        for path in sorted(folder.glob("*")):
            if path.suffix.lower() not in (".jpg", ".jpeg", ".png"):
                continue
            try:
                with Image.open(path) as source:
                    perceptual.append(cosine_hash(ImageOps.exif_transpose(source)))
            except OSError:
                continue
    return ids, hashes, keys, perceptual


def new_rgb(payload):
    with Image.open(BytesIO(payload)) as source:
        if getattr(source, "n_frames", 1) != 1:
            raise ValueError("animated")
        if source.format == "PNG" and payload[24] == 16:
            raise ValueError("higher_than_8_bit")
        if source.mode in ("I", "F", "I;16", "I;16B", "I;16L"):
            raise ValueError("higher_than_8_bit")
        image = ImageOps.exif_transpose(source)
        if "A" in image.getbands() or "transparency" in image.info:
            if image.convert("RGBA").getchannel("A").getextrema() != (255, 255):
                raise ValueError("transparency")
        if image.info.get("icc_profile"):
            profile = ImageCms.ImageCmsProfile(BytesIO(image.info["icc_profile"]))
            image = ImageCms.profileToProfile(image, profile, ImageCms.createProfile("sRGB"), outputMode="RGB")
        image = image.convert("RGB")
        # Drop EXIF, text chunks, embedded prompts and workflow metadata.
        return Image.frombytes("RGB", image.size, image.tobytes())


def local_candidates(folder, counts):
    patterns = "*.{png,PNG,jpg,JPG,jpeg,JPEG,webp,WEBP}"
    output = subprocess.run(["rg", "--files", "--hidden", "-0", "-g", patterns, folder],
                            check=True, capture_output=True).stdout
    groups = defaultdict(list)
    for raw in output.split(b"\x00"):
        if not raw:
            continue
        path = Path(os.fsdecode(raw))
        try:
            if path.suffix.lower() == ".png":
                with path.open("rb") as f:
                    header = f.read(29)
                if len(header) != 29 or header[:8] != b"\x89PNG\r\n\x1a\n" or header[12:16] != b"IHDR":
                    raise ValueError("header")
                w, h = struct.unpack(">II", header[16:24])
                if header[24] == 16:
                    counts["higher_than_8_bit"] += 1
                    continue
            else:
                with Image.open(path) as source:
                    w, h = orientation_size(source)
        except (OSError, ValueError, struct.error):
            counts["bad_header"] += 1
            continue
        cell = resolution(w, h)
        if cell:
            groups[cell].append(path)
        else:
            counts["outside_resolution_or_aspect"] += 1
    for cell in groups:
        groups[cell].sort(key=lambda path: rank(str(path.relative_to(folder))))
    return {k: deque(v) for k, v in groups.items()}


def commons_query(**params):
    url = COMMONS_API + "?" + urlencode(dict(action="query", format="json", formatversion=2,
                                            maxlag=5, prop="imageinfo", **params))
    for attempt in range(4):
        try:
            with urlopen(Request(url, headers={"User-Agent": USER_AGENT}), timeout=25) as response:
                result = json.load(response)
            if "error" in result:
                raise ValueError(result["error"])
            return result
        except (OSError, ValueError):
            if attempt == 3:
                raise
            time.sleep(3 * (attempt + 1))


def index_commons(path):
    if path.exists():
        raise SystemExit(f"Index already exists at {path}")
    path.parent.mkdir(parents=True, exist_ok=True)
    continuation = {}
    with path.with_suffix(".tmp").open("w") as index:
        counts = write_commons_index(index)
    path.with_suffix(".tmp").replace(path)
    print(dict(sorted(counts.items())), flush=True)


def add_commons_pages(index, result, seen, counts, indexed_from):
    for page in result.get("query", {}).get("pages", []):
        image = page.get("imageinfo", [{}])[0]
        if image.get("mime") != "image/jpeg" or page["pageid"] in seen:
            continue
        cell = resolution(image["width"], image["height"])
        if cell is not None:
            counts[cell] += 1
            seen.add(page["pageid"])
            index.write(json.dumps(dict(title=page["title"], id=page["pageid"], origin=indexed_from,
                                        **image)) + "\n")


def extend_small_commons(index, seen, counts):
    # Featured files rarely include 1–2 MP images, especially tall portraits.
    for widths, heights in (("450,850", "1200,3000"), ("820,1150", "1190,1550"),
                            ("1150,1550", "820,1150"), ("1250,3000", "450,850")):
        for subject in ('incategory:"Quality images"', "architecture", "nature", "animals", "people"):
            search = f"{subject} filemime:jpeg fileres:1000,1414 filew:{widths} fileh:{heights}"
            result = commons_query(generator="search", gsrsearch=search, gsrnamespace=6, gsrlimit=100,
                                   iiprop="size|url|mime|sha1")
            add_commons_pages(index, result, seen, counts, "commons-size-search")


def write_commons_index(index):
    continuation = {}
    counts = Counter()
    seen = set()
    while True:
        result = commons_query(generator="categorymembers", gcmtitle=COMMONS_CATEGORY,
                               gcmtype="file", gcmlimit=500, iiprop="size|url|mime|sha1",
                               **continuation)
        add_commons_pages(index, result, seen, counts, "commons-featured")
        continuation = result.get("continue")
        if continuation is None:
            break
        time.sleep(.3)
    extend_small_commons(index, seen, counts)
    return counts


def commons_candidates(metadata, ids, keys):
    groups = defaultdict(list)
    with metadata.open() as f:
        for line in f:
            row = json.loads(line)
            cell = resolution(row["width"], row["height"])
            if cell and str(row["id"]) not in ids and flickr_key(row["descriptionurl"]) not in keys:
                groups[cell].append(row)
    return {k: deque(sorted(v, key=lambda row: (row.get("origin") == "commons-size-search",
                                                rank(str(row["id"]))))) for k, v in groups.items()}


def unsplash_candidates(metadata, ids):
    groups = defaultdict(list)
    with metadata.open(newline="") as f:
        for row in csv.DictReader(f, delimiter="\t"):
            if not row.get("photo_width") or not row.get("photo_height"):
                continue
            cell = resolution(int(row["photo_width"]), int(row["photo_height"]))
            ident = "unsplash-" + row["photo_id"]
            if cell is None or ident in ids or not row.get("photographer_username"):
                continue
            url = urlparse(row["photo_image_url"])._replace(query="", fragment="").geturl()
            info = dict(id=ident, width=int(row["photo_width"]), height=int(row["photo_height"]),
                        url=url, descriptionurl=row["photo_url"], origin="unsplash-lite",
                        title=row.get("photo_description") or row["photo_id"],
                        author=row["photographer_username"], credit=row["photographer_username"],
                        license="https://unsplash.com/license")
            groups[cell].append(info)
    return {k: deque(sorted(v, key=lambda row: rank(row["id"]))) for k, v in groups.items()}


def fetch_original(row):
    parsed = urlparse(row["url"])
    expected = "images.unsplash.com" if row["origin"] == "unsplash-lite" else "upload.wikimedia.org"
    if parsed.scheme != "https" or parsed.hostname != expected:
        return "source_host", None
    for attempt in range(2):
        try:
            with urlopen(Request(row["url"], headers={"User-Agent": USER_AGENT}), timeout=15) as response:
                payload = response.read(40 * 1024 * 1024 + 1)
            if len(payload) > 40 * 1024 * 1024:
                return "source_too_large", None
            if row.get("sha1") and hashlib.sha1(payload).hexdigest() != row["sha1"]:
                return "source_hash_mismatch", None
            return "fetched", payload
        except HTTPError as error:
            if error.code == 429:
                retry = error.headers.get("Retry-After") or "600"
                return "rate_limited", int(retry) if retry.isdecimal() else 600
            if error.code < 500 and error.code != 408:
                return "http_" + str(error.code), None
        except (URLError, TimeoutError, ValueError, OSError):
            if attempt == 1:
                return "network_or_header", None
    return "network_or_header", None


def commons_attribution(candidates):
    response = commons_query(pageids="|".join(str(row["id"]) for row in candidates),
                             iiprop="extmetadata", iiextmetadatafilter="Artist|LicenseUrl|Attribution")
    rows = {}
    for page in response.get("query", {}).get("pages", []):
        data = page.get("imageinfo", [{}])[0].get("extmetadata", {})
        if not data:
            continue
        license_url = data.get("LicenseUrl", {}).get("value", "").replace("http://", "https://", 1)
        # Restrict the image pool to licenses that permit redistribution and adaptation.
        if not re.fullmatch(r"https://creativecommons\.org/(?:licenses/(?:by|by-sa)/[234]\.\d+|publicdomain/zero/1\.0)/?", license_url):
            continue
        artist = data.get("Artist", {}).get("value", "")
        artist = " ".join(unescape(re.sub(r"<[^>]*>", " ", artist)).split())
        attribution = data.get("Attribution", {}).get("value", "")
        attribution = " ".join(unescape(re.sub(r"<[^>]*>", " ", attribution)).split())
        if artist:
            rows[page["pageid"]] = dict(author=artist, credit=attribution or artist, license=license_url)
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--local", type=Path)
    parser.add_argument("--commons-index", type=Path)
    parser.add_argument("--unsplash-photos", type=Path)
    parser.add_argument("--index-commons", type=Path)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--per-cell", type=int, default=16)
    parser.add_argument("--count", type=int, default=512, help="size of the separate local workload")
    parser.add_argument("--public-count", type=int, help="total public images when --per-cell is a cap")
    parser.add_argument("--workers", type=int, default=2)
    args = parser.parse_args()
    if args.index_commons:
        index_commons(args.index_commons)
        return
    if args.out is None or min(args.per_cell, args.count, args.workers) < 1:
        parser.error("sampling requires --out and positive sample/worker counts")
    if bool(args.local) == bool(args.commons_index or args.unsplash_photos):
        parser.error("provide either --local or one or more public metadata sources")
    if args.public_count is not None and (args.local or not 1 <= args.public_count <= args.per_cell * len(BANDS) * len(SHAPES)):
        parser.error("invalid public corpus size for the specified cap")
    args.out.mkdir(parents=True, exist_ok=True)
    root = args.out.resolve()
    manifest = root / "manifest.csv"
    if manifest.exists():
        raise SystemExit(f"Frozen manifest already exists at {manifest}")
    (root / "frames").mkdir(exist_ok=True)
    old_ids, seen_hashes, old_keys, seen_phash = old_inputs()
    rows = []
    counts = Counter()
    cells = Counter()
    seen_author = set()
    provisional = root / "selection.jsonl"
    if provisional.exists():
        for line in provisional.read_text().splitlines():
            v = json.loads(line)
            row = v["row"]
            assert (root / row["path"]).is_file()
            seen_hashes.update((row["source_sha256"], row["pixels_sha256"]))
            seen_phash.append(int(v["phash"], 16))
            cells[int(row["mp_band"]), row["aspect"]] += 1
            if v.get("author_key"):
                seen_author.add(v["author_key"])
            rows.append(row)
    if args.local:
        args.local = args.local.resolve()
        groups = local_candidates(args.local, counts)
        available = {f"{band}:{shape}": len(queue) for (band, shape), queue in groups.items()}
    else:
        available = None
    keys_done = {r["source_id"] for r in rows}
    with provisional.open("a", buffering=1) as log:
        def accept(payload, info=None):
            raw_hash = sha(payload)
            if raw_hash in seen_hashes:
                return "known_input_or_duplicate"
            author_key = info["author"].casefold() if info else ""
            if author_key and author_key in seen_author:
                return "same_photographer"
            try:
                image = new_rgb(payload)
            except (ValueError, OSError, ImageCms.PyCMSError):
                return "decode_or_unsupported_color"
            w, h = image.size
            if info and sorted((w, h)) != sorted((info["width"], info["height"])):
                return "source_dimensions_mismatch"
            cell = resolution(w, h)
            if cell is None:
                return "outside_resolution_or_aspect"
            if info and cells[cell] >= args.per_cell:
                return "quota_filled"
            content = sha(image.tobytes())
            phash = cosine_hash(image)
            if content in seen_hashes or any((phash ^ earlier).bit_count() <= 5 for earlier in seen_phash):
                return "known_input_or_near_duplicate"
            seen_hashes.update((content, raw_hash))
            seen_phash.append(phash)
            if author_key:
                seen_author.add(author_key)
            ident = content[:20]
            path = root / "frames" / (ident + ".png")
            image.save(path.with_suffix(".tmp"), format="PNG", compress_level=1)
            path.with_suffix(".tmp").replace(path)
            row = dict(id=ident, path=str(path.relative_to(root)), tag="photo" if info else "comfy",
                       split="holdout", width=w, height=h, megapixels=f"{w*h/1_000_000:.6f}",
                       mp_band=cell[0], aspect=cell[1], source_sha256=raw_hash, pixels_sha256=content,
                       origin=info.get("origin", "commons-featured") if info else "local-comfy",
                       source_id=str(info["id"]) if info else raw_hash[:24],
                       author=info["credit"] if info else "",
                       title=info["title"] if info else "",
                       license=info["license"] if info else "",
                       source_url=info["url"] if info else "",
                       landing_url=info["descriptionurl"] if info else "")
            rows.append(row)
            cells[cell] += 1
            log.write(json.dumps(dict(row=row, phash=f"{phash:016x}", author_key=author_key))+"\n")
            return "accepted"

        if args.local:
            while len(rows) < args.count and any(groups.values()):
                for cell, queue in sorted(groups.items()):
                    if len(rows) == args.count:
                        break
                    while queue:
                        candidate = queue.popleft()
                        try:
                            status=accept(candidate.read_bytes())
                        except OSError:
                            status="source_unreadable"
                        counts[status]+=1
                        if status=="accepted":
                            break
            if len(rows) != args.count:
                raise SystemExit("Requested local sample size has not filled. selection.jsonl retains progress.")
        else:
            target = {(b, s) for b in BANDS for s in SHAPES}
            total = args.public_count or args.per_cell * len(target)
            sources = []
            if args.unsplash_photos:
                sources.append(("unsplash", unsplash_candidates(args.unsplash_photos, old_ids | keys_done)))
            if args.commons_index:
                sources.append(("commons", commons_candidates(args.commons_index, old_ids | keys_done, old_keys)))
            with ThreadPoolExecutor(args.workers) as pool:
                for source, groups in sources:
                    retry_file = root / (source + "-retry-after")
                    if retry_file.exists() and float(retry_file.read_text()) > time.time():
                        print("provider cooldown", source, flush=True)
                        continue
                    retry_after = 0
                    while not retry_after and len(rows) < total:
                        batch = []
                        for cell, queue in sorted(groups.items()):
                            need = min(3, args.per_cell - cells[cell], len(queue))
                            batch.extend(queue.popleft() for _ in range(need))
                        if not batch:
                            break
                        if source == "commons":
                            attributes = commons_attribution(batch)
                            permitted = [row | attributes[row["id"]] for row in batch if row["id"] in attributes]
                        else:
                            permitted = batch
                        counts["unsupported_license_or_missing_attribution"] += len(batch) - len(permitted)
                        step = args.workers
                        for start in range(0, len(permitted), step):
                            chunk = permitted[start:start + step]
                            for row, (status, payload) in zip(chunk, pool.map(fetch_original, chunk)):
                                if status == "fetched" and len(rows) < total:
                                    status = accept(payload, row)
                                if status == "rate_limited":
                                    retry_after = max(retry_after, payload)
                                counts[status] += 1
                            if retry_after:
                                retry_file.write_text(str(time.time() + retry_after))
                                print("provider cooldown", source, retry_after, flush=True)
                                break
                            if len(rows) == total:
                                break
                            if source == "commons":
                                time.sleep(0.5)
                        print("accepted", len(rows), dict(sorted(cells.items())), dict(counts), flush=True)
            if len(rows) != total or any(cells[p] == 0 for p in target):
                raise SystemExit("Requested public strata have not filled. selection.jsonl retains progress.")
    if not rows:
        raise SystemExit("No eligible images")
    with manifest.with_suffix(".csv.tmp").open("w",newline="") as f:
        writer=csv.DictWriter(f,fieldnames=COLUMNS)
        writer.writeheader()
        writer.writerows(rows)
    manifest.with_suffix(".csv.tmp").replace(manifest)
    counts["accepted"] = len(rows)
    audit=dict(count=len(rows), source="local-comfy" if args.local else "public-photos", sample_seed=SEED,
               manifest_sha256=sha(manifest.read_bytes()), eligible_local_headers=available,
               origins=Counter(row["origin"] for row in rows),
               cells={f"{b}:{s}":n for (b,s),n in sorted(cells.items())}, events=counts)
    if not args.local:
        audit["source_metadata_sha256"] = {
            name: sha(path.read_bytes()) for name, path in
            (("commons", args.commons_index), ("unsplash", args.unsplash_photos)) if path
        }
    (root/"selection.json").write_text(json.dumps(audit,indent=2)+"\n")
    print(json.dumps(audit,indent=2))

if __name__ == "__main__":
    main()
