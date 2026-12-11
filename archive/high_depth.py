"""Measure native-depth YUV444 RD in PQ and HLG code values, including exact lossless."""
import argparse
import hashlib
import json
from pathlib import Path
import tempfile

import numpy as np
from benchmark import bd_rate, normalized_payload, run


def signal(depth, transfer):
    # Reproducible limited-range nonlinear Y'CbCr test signals with small code
    # steps, hard edges and detailed chroma. No display/tone mapping is applied.
    scale = 1 << (depth-8)
    y, x = np.mgrid[:139, :197]
    if transfer == 'hlg':
        luma = .13+.56*x/196+.14*np.sin(x*.41+y*.15)+.05*((y//17)%2)
        cb, cr = .2*np.sin(x*.11), .22*np.cos(y*.13+x*.09)
    else:
        luma = .04+.58*x/196+.28*((x//43+y//28)%2)
        luma += np.random.default_rng(80421).normal(0, .011, x.shape)
        cb, cr = .29*np.cos(y*.08+x*.12), .17*np.sin(x*.33+y*.14)
    planes = np.stack((16+219*luma, 128+224*cb, 128+224*cr))
    return np.rint(planes*scale).astype('<u2')


def decode_native(path, depth, shape, decoder):
    data, _ = run(['ffmpeg', '-nostdin', '-v', 'error', '-threads', '1', '-c:v', decoder,
                   '-i', path, '-frames:v', '1', '-pix_fmt', f'yuv444p{depth}le',
                   '-c:v', 'rawvideo', '-threads', '1', '-f', 'rawvideo', '-'])
    return np.frombuffer(data, dtype='<u2').reshape(shape)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for key in ('archive', 'aomenc', 'out'):
        p.add_argument('--'+key, type=Path, required=True)
    a = p.parse_args()
    rows, summary = [], []
    with tempfile.TemporaryDirectory() as d:
        t = Path(d)
        for depth in (10, 12):
            for transfer, tc in [('smpte2084', 16), ('hlg', 18)]:
                src = signal(depth, transfer)
                _, h, w = src.shape
                data = src.tobytes()
                (t/'in.raw').write_bytes(data)
                header = f'YUV4MPEG2 W{w} H{h} F1:1 Ip A1:1 C444p{depth} XCOLORRANGE=LIMITED\nFRAME\n'
                (t/'in.y4m').write_bytes(header.encode()+data)
                curves = dict(aom=[], cuda=[])
                for q in (0, 4, 8, 12, 16, 20, 24):
                    for engine in curves:
                        if engine == 'cuda':
                            out, obu = t/'out.avif', t/'color.obu'
                            out.unlink(missing_ok=True)
                            obu.unlink(missing_ok=True)
                            run([a.archive, '--engine', 'full', '--raw', t/'in.raw', '--size', f'{w}x{h}',
                                 '--depth', depth, '--format', '444', '--range', 'limited', '--cicp', f'9/{tc}/9',
                                 '--qindex', 4*q, '--verify', '--output', out, '--obu', obu])
                        else:
                            out = obu = t/'aom.obu'
                            run([a.aomenc, '--quiet', '--obu', '--usage=2', '--limit=1', '--lag-in-frames=0',
                                 '--end-usage=q', '--tune='+('iq' if q else 'psnr'), '--cpu-used=0',
                                 '--threads=1', f'--cq-level={q}',
                                 *([] if q else ['--enable-chroma-deltaq=0', '--deltaq-mode=0', '--enable-qm=0']),
                                 # aomenc 3.15.3 selects Professional from a 12-bit 444 Y4M header.
                                 # Forcing profile 2 calls the subsampling controls before codec initialization.
                                 f'--lossless={int(q == 0)}', '--profile=1',
                                 f'--bit-depth={depth}', f'--input-bit-depth={depth}', '--color-primaries=bt2020',
                                 f'--transfer-characteristics={transfer}', '--matrix-coefficients=bt2020ncl',
                                 '-o', out, t/'in.y4m'])
                        recon = decode_native(out, depth, src.shape, 'libdav1d')
                        if not np.array_equal(recon, decode_native(out, depth, src.shape, 'libaom-av1')):
                            raise ValueError(f'decoder mismatch: {engine}, {depth}, {transfer}, {q}')
                        if q == 0 and not np.array_equal(src, recon):
                            raise ValueError(f'lossless mismatch: {engine}, {depth}, {transfer}')
                        mse = ((src.astype(float)-recon)**2).mean(axis=(1, 2))
                        psnr = [float(10*np.log10(((1 << depth)-1)**2/e)) if e else None for e in mse]
                        row = dict(depth=depth, transfer=transfer, engine=engine, cq=q, psnr=psnr,
                                   payload=len(normalized_payload(obu)), source_sha256=hashlib.sha256(data).hexdigest())
                        rows.append(row)
                        if q and psnr[0] is not None:
                            curves[engine].append(dict(payload=row['payload'], psnr_y=psnr[0]))
                summary.append(dict(depth=depth, transfer=transfer, psnr_y_bd_rate=bd_rate(
                    curves['aom'], curves['cuda'], 'psnr_y')))
    a.out.write_text(json.dumps(dict(summary=summary, points=rows), indent=2)+'\n')
    print(json.dumps(summary, indent=2))


if __name__ == '__main__':
    main()
