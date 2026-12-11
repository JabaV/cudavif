"""Re-encode marked SDR benchmark points and check the measured AV1 bytes and AVIF size."""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image
from benchmark import planes_from_rgb

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests'))
from decoder_gate import avif_items


def sha(data):
    return hashlib.sha256(data).hexdigest()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ('archive', 'manifest', 'points'):
        p.add_argument('--' + name, type=Path, required=True)
    a = p.parse_args()
    with a.manifest.open(newline='') as f:
        sources = {r['id']: a.manifest.parent / r['path'] for r in csv.DictReader(f)}
    rows = [json.loads(line) for line in a.points.read_text().splitlines()]
    points = [r for r in rows if r['codec'] == 'cuda']
    if not points or {r['image'] for r in points} != set(sources):
        raise ValueError('benchmark points must cover exactly the input manifest')
    with tempfile.TemporaryDirectory() as tmp:
        t = Path(tmp)
        for name, path in sources.items():
            with Image.open(path) as im:
                planes = planes_from_rgb(np.array(im))
            digests = {r['source_planes_sha256'] for r in points if r['image'] == name}
            if digests != {sha(planes)}:
                raise ValueError(f'input plane checksum changed for {name}')
            (t / (name + '.raw')).write_bytes(planes.tobytes())
        for q in sorted({r['qindex'] for r in points}):
            selected = [r for r in points if r['qindex'] == q]
            jobs = [dict(id=i, source=r['image'] + '.raw', output=f'{i}.avif', width=r['width'],
                         height=r['height'], input_format='raw') for i, r in enumerate(selected)]
            manifest = t / 'manifest.json'
            manifest.write_text(json.dumps({'jobs': jobs}))
            subprocess.run([a.archive, '--manifest', manifest, '--engine', 'full', '--batch', '8',
                            '--qindex', str(q), '--cicp', '1/13/6'], check=True, stdout=subprocess.PIPE)
            for job, r in zip(jobs, selected):
                path = t / job['output']
                data = path.read_bytes()
                color, alpha, error = avif_items(data)
                if error or alpha is not None or len(data) != r['avif'] or sha(color) != r['payload_sha256']:
                    raise ValueError(f"changed result for {r['image']} at qindex {q}")
                path.unlink()
    print(json.dumps(dict(points=len(points), images=len(sources), search_sha256=sha(a.archive.read_bytes()),
                          matching_payload_sha256_and_file_bytes=True)))


if __name__ == '__main__':
    main()
