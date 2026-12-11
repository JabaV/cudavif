"""High-quality SDR 4:4:4 RD comparison. Inputs are sRGB PNGs listed in a CSV.
The files may be crops; preserve source_id when building a train/test split.
Encodes and nets are local. No inputs or results are sent to a service.
"""
import argparse
import csv
import hashlib
import json
import math
from pathlib import Path
import subprocess
import tempfile
import time

import numpy as np
from PIL import Image



def run(args):
    before = time.monotonic()
    p = subprocess.run([str(x) for x in args], capture_output=True)
    if p.returncode:
        raise RuntimeError(f"{args[0]}: {p.stderr.decode(errors='replace')[-2000:]}")
    return p.stdout, time.monotonic() - before


def planes_from_rgb(rgb):
    r, g, b = rgb.astype(np.float64).transpose(2, 0, 1)
    return np.rint(np.stack((.299*r + .587*g + .114*b,
                             -.168735892*r - .331264108*g + .5*b + 128,
                             .5*r - .418687589*g - .081312411*b + 128))).clip(0, 255).astype(np.uint8)


def rgb_from_planes(yuv):
    y, u, v = yuv.astype(np.float64)
    u -= 128
    v -= 128
    values = np.stack((y + 1.402*v, y - .344136*u - .714136*v, y + 1.772*u), axis=-1)
    return Image.fromarray(np.rint(values).clip(0, 255).astype(np.uint8))


def decode(path, w, h, codec="libdav1d"):
    raw, _ = run(["ffmpeg", "-nostdin", "-v", "error", "-threads", "1", "-c:v", codec,
                  "-i", path, "-frames:v", "1", "-c:v", "rawvideo", "-threads", "1", "-f", "rawvideo", "-"])
    return np.frombuffer(raw, dtype=np.uint8).reshape(3, h, w)


def normalized_payload(path):
    # AV1 low-overhead OBU stream. A temporal delimiter is not part of an AVIF item.
    data = path.read_bytes()
    return data[2:] if data.startswith(bytes((0x12, 0))) else data


def pchip_integral(x, y, lo, hi):
    """Shape-preserving cubic Hermite integration on strictly increasing x."""
    h = np.diff(x)
    slopes = np.diff(y) / h
    d = np.zeros(len(x))
    def endpoint(h0, h1, m0, m1):
        value = ((2*h0 + h1)*m0 - h0*m1)/(h0 + h1)
        if value * m0 <= 0:
            return 0.
        return 3*m0 if m0*m1 < 0 and abs(value) > 3*abs(m0) else value
    d[0] = endpoint(h[0], h[1], slopes[0], slopes[1])
    d[-1] = endpoint(h[-1], h[-2], slopes[-1], slopes[-2])
    for i in range(1, len(x)-1):
        if slopes[i-1]*slopes[i] > 0:
            w1, w2 = 2*h[i]+h[i-1], h[i]+2*h[i-1]
            d[i] = (w1+w2)/(w1/slopes[i-1]+w2/slopes[i])
    total = 0.
    for i, width in enumerate(h):
        left, right = max(lo, x[i]), min(hi, x[i+1])
        if left >= right:
            continue
        a = (d[i]+d[i+1]-2*slopes[i])/width**2
        b = (3*slopes[i]-2*d[i]-d[i+1])/width
        def primitive(t):
            return t*(y[i]+t*(d[i]/2+t*(b/3+t*a/4)))
        total += primitive(right-x[i])-primitive(left-x[i])
    return total


def bd_rate(a, b, metric, rate="payload"):
    # Return percent change in size of b relative to a on the common quality range.
    # Remove dominated points before interpolating, report overlap alongside the result.
    def curve(samples):
        kept = []
        for row in sorted(samples, key=lambda x: (x[rate], -x[metric])):
            if math.isfinite(row[metric]) and (not kept or row[metric] > kept[-1][0]):
                kept.append((row[metric], math.log(row[rate])))
        return np.array(kept)
    x, y = curve(a), curve(b)
    if len(x) < 4 or len(y) < 4:
        return None
    lo, hi = max(x[0, 0], y[0, 0]), min(x[-1, 0], y[-1, 0])
    if hi <= lo:
        return None
    dx = pchip_integral(x[:, 0], x[:, 1], lo, hi)
    dy = pchip_integral(y[:, 0], y[:, 1], lo, hi)
    return dict(percent=100*math.expm1((dy-dx)/(hi-lo)), low=lo, high=hi)


def block_ssim(x, y):
    # Non-overlapping 8x8 luma windows with population moments. Record the definition.
    h,w=x.shape
    h,w=h-h%8,w-w%8
    def windows(a):
        return a[:h,:w].astype(float).reshape(h//8,8,w//8,8).transpose(0,2,1,3).reshape(-1,64)
    a,b=windows(x),windows(y)
    ma,mb=a.mean(1),b.mean(1)
    covariance=((a-ma[:,None])*(b-mb[:,None])).mean(1)
    c1,c2=(.01*255)**2,(.03*255)**2
    return float(np.mean((2*ma*mb+c1)*(2*covariance+c2)/((ma*ma+mb*mb+c1)*(a.var(1)+b.var(1)+c2))))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    for key in ["manifest", "out", "aomenc", "metric"]:
        ap.add_argument("--"+key, type=Path, required=True)
    enc = ap.add_mutually_exclusive_group(required=True)
    enc.add_argument("--stock", type=Path)
    enc.add_argument("--only-aom", action="store_true")
    ap.add_argument("--cached-aom", type=Path, help="points.jsonl from identical anchors and planes")
    ap.add_argument("--finalists", type=int, choices=[1,2], default=1)
    ap.add_argument("--engine", default="full", choices=["full","fixed8-cuda","fixed8-reference"])
    enc.add_argument("--archive", type=Path)
    ap.add_argument("--mux", type=Path, help="archive-mux-sample to measure complete libaom AVIF files")
    ap.add_argument("--butteraugli", type=Path)
    ap.add_argument("--cpu-used", default="0,1,2")
    ap.add_argument("--q", default="4,8,12,16,20,24")
    ap.add_argument("--threads", type=int, default=1)
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    cpus = [int(c) for c in args.cpu_used.split(",")]
    qs = [int(q) for q in args.q.split(",")]
    curves = []
    anchor_hash=hashlib.sha256(args.aomenc.read_bytes()).hexdigest()
    candidate=args.archive or args.stock
    candidate_hash=hashlib.sha256(candidate.read_bytes()).hexdigest() if candidate else None
    metric_hash=hashlib.sha256(args.metric.read_bytes()).hexdigest()
    butter_hash=hashlib.sha256(args.butteraugli.read_bytes()).hexdigest() if args.butteraugli else None
    cached={}
    if args.cached_aom:
        for line in args.cached_aom.read_text().splitlines():
            row=json.loads(line)
            if args.mux and not row.get("avif"):
                continue
            if row.get("anchor_sha256")==anchor_hash and row.get("threads")==args.threads and row.get("metric_sha256")==metric_hash and row.get("butter_sha256")==butter_hash:
                cached[(row["image"],row["codec"],row["q"],row["source_planes_sha256"])]=row
    with args.manifest.open(newline="") as f:
        images = list(csv.DictReader(f))
    with tempfile.TemporaryDirectory(dir=args.out) as temp, (args.out/"points.jsonl").open("w") as log:
        t = Path(temp)
        for image in images:
            src = args.manifest.parent / image["path"]
            with Image.open(src) as im:
                if im.mode != "RGB" or im.info.get("icc_profile"):
                    raise ValueError("SDR benchmark requires normalized RGB8 sRGB input")
                rgb = np.array(im)
            h, w, _ = rgb.shape
            yuv = planes_from_rgb(rgb)
            (t/"src.raw").write_bytes(yuv.tobytes())
            (t/"src.y4m").write_bytes(f"YUV4MPEG2 W{w} H{h} F1:1 Ip A1:1 C444 XCOLORRANGE=FULL\nFRAME\n".encode() + yuv.tobytes())
            rgb_from_planes(yuv).save(t/"ref.png")
            digest=hashlib.sha256(yuv).hexdigest()
            group = {}
            for codec in ([] if args.only_aom else ["cuda"]) + [f"aom{c}" for c in cpus]:
                group[codec] = []
                for q in qs:
                    key=(image["id"],codec,q,digest)
                    if codec.startswith("aom") and key in cached:
                        row=cached[key]
                        row.update(width=w,height=h,encoder_sha256=anchor_hash)
                        group[codec].append(row)
                        log.write(json.dumps(row)+"\n")
                        continue
                    avif_size = None
                    selected = None
                    if codec == "cuda" and args.stock:
                        out = t/"gpu.avif"
                        _, wall = run([args.stock, src, out, "--preset", "slow", "--small-preset", "none",
                                       "--tiles", "0.000001,0,0", "--yuv", "444", "--cpu-entropy", "--debug-outputs", "--qindex", max(1, 4*q)])
                        sample = normalized_payload(t/"gpu.avif.obu")
                        avif_size = out.stat().st_size
                    elif codec == "cuda":
                        out = t/"gpu.avif"
                        out.unlink(missing_ok=True)
                        obu = t/"gpu.obu"
                        obu.unlink(missing_ok=True)
                        message, wall = run([args.archive, "--raw", t/"src.raw", "--size", f"{w}x{h}", "--format", "444",
                                       "--cicp", "1/13/6", "--engine", args.engine, "--finalists", args.finalists, "--qindex", max(1, 4*q), "--output", out, "--obu", obu])
                        selected = json.loads(message)['alternate_sample_mask']
                        sample = normalized_payload(obu)
                        avif_size = out.stat().st_size
                    else:
                        out = t/"cpu.obu"
                        _, wall = run([args.aomenc, "--quiet", "--obu", "--usage=2", "--limit=1", "--lag-in-frames=0",
                                       "--end-usage=q", "--tune=iq", "--profile=1", "--i444", "--width="+str(w),
                                       "--height="+str(h), "--threads="+str(args.threads), "--cpu-used="+codec[3:],
                                       "--cq-level="+str(q), "--color-primaries=bt709", "--transfer-characteristics=srgb",
                                       "--matrix-coefficients=bt601", "-o", out, t/"src.y4m"])
                        sample = normalized_payload(out)
                        if args.mux:
                            packaged = t/"cpu.avif"
                            run([args.mux, out, packaged])
                            out = packaged
                            avif_size = out.stat().st_size
                    dec = decode(out, w, h)
                    if not np.array_equal(dec, decode(out, w, h, "libaom-av1")):
                        raise ValueError(f"Decoder mismatch: {src}, {codec}, {q}")
                    rgb_from_planes(dec).save(t/"dec.png")
                    score = float(run([args.metric, t/"ref.png", t/"dec.png"])[0].strip())
                    mse = np.mean((yuv.astype(float)-dec)**2, axis=(1, 2))
                    psnr = [-10*math.log10(e/65025) if e else None for e in mse]
                    row = dict(image=image["id"], tag=image.get("tag"), split=image.get("split"), codec=codec,
                               q=q, anchor_sha256=anchor_hash, metric_sha256=metric_hash, butter_sha256=butter_hash, threads=args.threads, payload=len(sample), avif=avif_size, psnr=psnr, ssimulacra2=score,
                               wall_s=wall, source_planes_sha256=digest, ssim_y=block_ssim(yuv[0],dec[0]))
                    row.update(width=w,height=h,encoder_sha256=candidate_hash if codec=="cuda" else anchor_hash,
                               payload_sha256=hashlib.sha256(sample).hexdigest(),recon_sha256=hashlib.sha256(dec).hexdigest())
                    if codec=="cuda":
                        row.update(qindex=max(1,4*q),search=args.engine if args.archive else "upstream-slow",
                                   finalists=args.finalists if args.archive else 1)
                        row['alternate_sample_mask']=selected
                    if args.butteraugli:
                        row["butteraugli"] = float(run([args.butteraugli,t/"ref.png",t/"dec.png"])[0].split()[0])
                    log.write(json.dumps(row)+"\n")
                    log.flush()
                    group[codec].append(row)
            if args.only_aom:
                continue
            for speed in cpus:
                curves.append(dict(image=image["id"], tag=image.get("tag"), speed=speed,
                                   bd=bd_rate(group[f"aom{speed}"], group["cuda"], "ssimulacra2")))
            (args.out/"curves.json").write_text(json.dumps(curves, indent=2)+"\n")


if __name__ == "__main__":
    main()

