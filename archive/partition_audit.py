"""Replay structural alternatives for the final coded square of each development crop."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

import numpy as np
from PIL import Image
from benchmark import decode, planes_from_rgb, rgb_from_planes

BRANCHES = ('original', 'none', 'horz', 'vert', 'split', 'split8', 'split4')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ('archive', 'probe', 'metric', 'manifest', 'out'):
        p.add_argument('--' + name, required=True, type=Path)
    args = p.parse_args()
    with args.manifest.open(newline='') as f:
        sources = list(csv.DictReader(f))
    cases = []
    with tempfile.TemporaryDirectory() as tmp:
        t = Path(tmp)
        for n in (16, 32):
            w, h = 64 + n, 63 + n
            jobs, planes, references = [], [], []
            hashes, controls = {}, {}
            for i, src in enumerate(sources):
                with Image.open(args.manifest.parent / src['path']) as im:
                    if im.width < w or im.height < h:
                        raise ValueError(f"source too small: {src['id']}")
                    x, y = (im.width - w) // 2, (im.height - h) // 2
                    source = planes_from_rgb(np.array(im.convert('RGB').crop((x, y, x+w, y+h))))
                planes.append(source)
                raw = t / f'{i}.raw'
                ref = t / f'{i}.png'
                raw.write_bytes(source.tobytes())
                rgb_from_planes(source).save(ref)
                references.append(ref)
                jobs.append(dict(id=i, source=raw.name, output=f'{i}.avif', width=w, height=h, input_format='raw'))
                cases.append(dict(image=src['id'], tag=src['tag'], width=w, height=h, coded_node=n,
                                  source_planes_sha256=hashlib.sha256(source).hexdigest(), branches={}))
            manifest = t / 'jobs.json'
            manifest.write_text(json.dumps({'jobs': jobs}))
            cohort = cases[-len(jobs):]
            for branch in ('production', *BRANCHES):
                env = os.environ.copy()
                prefix = t / f'prefix-{n}-{branch}'
                if branch != 'production':
                    prefix.mkdir()
                    env.update(ARCHIVE_PROBE_TREE=branch, ARCHIVE_PROBE_PREFIX=str(prefix))
                cmd = [args.archive if branch == 'production' else args.probe, '--manifest', manifest,
                       '--batch', str(len(jobs)), '--qindex', '48', '--cicp', '1/13/6', '--verify']
                result = subprocess.run(cmd, env=env, capture_output=True, text=True)
                if result.returncode:
                    raise RuntimeError(result.stdout + result.stderr)
                for i, job in enumerate(jobs):
                    file = t / job['output']
                    data = file.read_bytes()
                    if branch == 'production':
                        controls[i] = hashlib.sha256(data).hexdigest()
                    else:
                        prefix_hash = hashlib.sha256((prefix / f'{i}.bin').read_bytes()).hexdigest()
                        if branch == 'original':
                            if controls[i] != hashlib.sha256(data).hexdigest():
                                raise ValueError('audit already differs from production before the intervention')
                            hashes[i] = prefix_hash
                            cohort[i]['spatial_prefix_sha256'] = prefix_hash
                        elif hashes[i] != prefix_hash:
                            raise ValueError(f'changed input reconstruction or context for {i}, {branch}')
                        recon = decode(file, w, h)
                        if not np.array_equal(recon, decode(file, w, h, 'libaom-av1')):
                            raise ValueError('independent decoders disagree')
                        error = (recon.astype(np.int32) - planes[i]) ** 2
                        decoded = t / 'decoded.png'
                        rgb_from_planes(recon).save(decoded)
                        score = float(subprocess.check_output([args.metric, references[i], decoded]))
                        cohort[i]['branches'][branch] = dict(
                            file_bytes=len(data), file_sha256=hashlib.sha256(data).hexdigest(), ssimulacra2=score,
                            displayed_sse=[int(v) for v in error.sum(axis=(1, 2))],
                            visible_node_sse=[int(v) for v in error[:, 64:, 64:].sum(axis=(1, 2))])
                    file.unlink()
    for c in cases:
        variants = c['branches']
        base = variants['original']
        c['strict_size_and_ssimulacra2_wins'] = [
            name for name, v in variants.items()
            if v['file_bytes'] < base['file_bytes'] and v['ssimulacra2'] >= base['ssimulacra2']]
        c['strict_size_and_plane_sse_wins'] = [
            name for name, v in variants.items() if v['file_bytes'] < base['file_bytes'] and
            all(x <= y for x, y in zip(v['displayed_sse'], base['displayed_sse']))]
        c['different_payloads'] = len({v['file_sha256'] for v in variants.values()})
    report = dict(qindex=48, corpus='development, center crops', independent_decoders=['libdav1d','libaom-av1'],
                  all_spatial_prefixes_equal=True, all_originals_equal_production=True, cases=cases)
    args.out.write_text(json.dumps(report, indent=2) + '\n')
    print(len(cases), 'nodes,', sum(bool(c['strict_size_and_ssimulacra2_wins']) for c in cases),
          'with a smaller complete AVIF at equal or higher SSIMULACRA2')


if __name__ == '__main__':
    main()
