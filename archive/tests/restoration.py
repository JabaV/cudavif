"""Check exact loop restoration in independently decoded AVIF files."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

import numpy as np


def run(args):
    return subprocess.run([str(x) for x in args], check=True, stdout=subprocess.PIPE).stdout


parser = argparse.ArgumentParser()
parser.add_argument('--archive', required=True)
parser.add_argument('--replay', required=True)
parser.add_argument('--ffmpeg', required=True)
args = parser.parse_args()
rng = np.random.default_rng(893546)
cases = [
    ('444', 8, 514, 517, 64, 0, 7, 0),
    ('444', 10, 203, 137, 64, 0, 7, 0),
    ('444', 12, 127, 199, 128, 0, 1, 6),
    ('420', 8, 261, 127, 64, 1, 6, 1),
    ('420', 10, 129, 143, 128, 1, 7, 0),
    ('420', 12, 255, 183, 256, 0, 7, 0),
    ('400', 8, 1, 1, 64, 0, 1, 0),
    ('400', 10, 4101, 17, 64, 0, 1, 0),
    ('444', 8, 4101, 77, 128, 0, 7, 0),
]
with tempfile.TemporaryDirectory() as path:
    d = Path(path)
    for fmt, depth, w, h, unit, shift, sgr, wiener in cases:
        planes = [(w,h)]
        if fmt != '400':
            c = ((w+1)//2,(h+1)//2) if fmt == '420' else (w,h)
            planes.extend([c,c])
        dtype = np.uint8 if depth == 8 else np.dtype('<u2')
        data = bytearray()
        for x,y in planes:
            samples = rng.integers(0,1<<depth,(y,x),dtype=dtype)
            samples[:,0::11] = 0
            samples[:,1::11] = (1<<depth)-1
            data.extend(samples.tobytes())
        raw = d/'src.raw'
        raw.write_bytes(data)
        sample = d/'input.obu'
        base = d/'base.avif'
        gpu = d/'gpu.avif'
        out = d/'expected.raw'
        run([args.archive,'--raw',raw,'--output',base,'--obu',sample,'--size',f'{w}x{h}', '--format',fmt,
             '--depth',depth,'--qindex',80,'--cicp','1/13/6'])
        name = 'gray' if fmt == '400' else f'yuv{fmt}p'
        if depth > 8:
            name += f'{depth}le'
        for rate in (-1,1):
            meta = run([args.replay,sample,raw,gpu,out,unit,shift,wiener,rate,sgr])
            pixels = out.read_bytes()
            assert len(pixels)==len(data)
            for decoder in ('libdav1d','libaom-av1'):
                actual = run([args.ffmpeg,'-nostdin','-v','error','-threads',1,'-c:v',decoder,'-i',gpu,
                                '-frames:v',1, '-pix_fmt',name, '-c:v','rawvideo','-threads',1,'-f','rawvideo','-'])
                assert len(actual)==len(pixels),(fmt,depth,w,h,rate,decoder,len(actual),len(pixels))
                if pixels!=actual:
                    p = np.frombuffer(pixels,dtype=dtype)
                    a = np.frombuffer(actual,dtype=dtype)
                    first = np.nonzero(p!=a)[0]
                    raise ValueError((fmt,depth,w,h,unit,shift,sgr,wiener,rate,decoder,len(first),
                                      first[:12].tolist(),p[first[:12]].tolist(),a[first[:12]].tolist()))
            result = json.loads(meta)
            if rate < 0:
                assert all(n > 0 for i,n in enumerate(result['selected']) if (sgr | wiener) & (1 << i))
            print(f"{fmt} {depth}-bit {w}x{h} unit={unit} rate={rate}", flush=True)
        for f in (base,sample,gpu,out):f.unlink()
