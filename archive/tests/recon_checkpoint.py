"""Check byte-exact AVIFs when reconstruction pauses between SB leaves."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import random
import re
import subprocess
import tempfile


def source_planes(w, h, seed):
    noise = random.Random(seed).randbytes(w * h)
    planes = [bytearray(w * h) for _ in range(3)]
    for y in range(h):
        for x in range(w):
            i = y * w + x
            band = (x // 8 + 3 * (y // 8)) % 7
            planes[0][i] = ((x + y) * (band + 1) + noise[i] // 3) & 255
            planes[1][i] = (30 * band + x % 16) & 255
            planes[2][i] = (37 * (6 - band) + y % 8) & 255
    return b"".join(planes)


def encode(binary, directory, inputs, cut, pool=False):
    directory.mkdir()
    jobs = [dict(id=i, source=str(source), output=f"{i}.avif", width=w, height=h, input_format="raw")
            for i, (source, w, h) in enumerate(inputs)]
    manifest = directory / "jobs.json"
    manifest.write_text(json.dumps(dict(jobs=jobs)))
    env = os.environ | {"GP_RECON_LEAF_CUT": str(cut), "GP_RECON_LUMA_POOL": str(int(pool)), "GP_POISON_SMEM": "1"}
    command = [binary, "--manifest", manifest, "--engine", "full", "--qindex", "48", "--format", "444",
               "--cicp", "1/13/6", "--verify", "--batch", "8"]
    result = subprocess.run(command, capture_output=True, text=True, env=env, timeout=90)
    if result.returncode:
        raise RuntimeError(f"cut {cut}: {result.stderr[-1500:]} {result.stdout[-1500:]}")
    rows = [json.loads(line) for line in result.stdout.splitlines()]
    if len(rows) != len(jobs) or not all(row["ok"] for row in rows):
        raise RuntimeError(f"cut {cut}: incomplete outputs")
    resumed = [int(n) for n, leaf in re.findall(r"recon resumed (\d+) SBs after (\d+) leaves", result.stderr)
               if int(leaf) == cut]
    if cut and not resumed:
        raise RuntimeError(f"cut {cut}: the checkpoint backend did not report execution")
    pooled = [int(n) for n in re.findall(r"recon consumed (\d+) pooled luma leaves", result.stderr)]
    if pool and not pooled:
        raise RuntimeError(f"cut {cut}: the luma pool did not report execution")
    return [directory / job["output"] for job in jobs], sum(resumed), sum(pooled)


def decoded_hash(path, decoder):
    command = ["ffmpeg", "-nostdin", "-v", "error", "-threads", "1", "-c:v", decoder, "-i", path,
               "-frames:v", "1", "-c:v", "rawvideo", "-threads", "1", "-f", "rawvideo", "-"]
    data = subprocess.check_output(command, timeout=10)
    if not data:
        raise RuntimeError(f"{decoder} produced no pixels for {path}")
    return hashlib.sha256(data).digest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", type=Path, required=True)
    args = parser.parse_args()
    binary = args.bin.resolve(strict=True)
    geometries = [(65, 67), (71, 143), (257, 193), (193, 257), (4101, 69), (719, 361)]
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        inputs = []
        for i, (w, h) in enumerate(geometries):
            raw = root / f"{i}.raw"
            raw.write_bytes(source_planes(w, h, i))
            inputs.append((raw, w, h))
        stock, _, _ = encode(binary, root / "baseline", inputs, 0)
        evidence = {}
        for cut in (1, 8, 256):
            staged, resumed, _ = encode(binary, root / f"cut-{cut}", inputs, cut)
            for old, new in zip(stock, staged):
                if old.read_bytes() != new.read_bytes():
                    raise RuntimeError(f"cut {cut}: {new.name} differs from the original schedule")
            if cut == 1 and not resumed:
                raise RuntimeError("cut 1 did not resume any SB")
            if cut == 256 and resumed:
                raise RuntimeError("a 64x64 SB cannot have more than 256 leaves")
            evidence[cut] = resumed
        pool_evidence = {}
        for cut in (1, 8):
            staged, resumed, pooled = encode(binary, root / f"pool-{cut}", inputs, cut, pool=True)
            if resumed != evidence[cut] or pooled > resumed:
                raise RuntimeError(f"cut {cut}: invalid checkpoint/pool counts")
            for old, new in zip(stock, staged):
                if old.read_bytes() != new.read_bytes():
                    raise RuntimeError(f"cut {cut}: pooled {new.name} differs from the original schedule")
                if cut == 1 and decoded_hash(new, "libdav1d") != decoded_hash(new, "libaom-av1"):
                    raise RuntimeError(f"independent decoders disagree on {new.name}")
            pool_evidence[cut] = pooled
        if not pool_evidence[1]:
            raise RuntimeError("cut 1 did not use any detached luma work")
    print(json.dumps(dict(images=len(geometries), identical_avifs=len(geometries) * (len(evidence) + len(pool_evidence)),
                          resumed_superblocks_by_cut=evidence, pooled_leaves_by_cut=pool_evidence,
                          independent_decoder_agreement=True)))


if __name__ == "__main__":
    main()
