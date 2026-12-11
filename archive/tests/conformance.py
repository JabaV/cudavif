"""Archive profile gate. All files including outputs are private to the test."""
import argparse
import json
import re
import struct
import zlib
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image, ImageCms, PngImagePlugin
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tests"))
from decoder_gate import avif_items


def call(args, ok=True):
    p = subprocess.run([str(v) for v in args], capture_output=True)
    if (p.returncode == 0) != ok:
        raise RuntimeError(f"{args}: {p.returncode}\n{p.stdout[-1400:]}\n{p.stderr[-1400:]}")
    return p.stdout


def decoders(a, folder, sample, recon, depth, mono):
    src = folder / "container-item.obu"
    if a.replay:
        src.write_bytes(sample)
        call([a.replay,src])
    src.write_bytes(b'\x12\x00' + sample)
    for exe in [a.dav1d, a.aomdec]:
        dest = folder / "decoded.yuv"
        dest.unlink(missing_ok=True)
        if exe == a.dav1d:
            call([exe, "-q", "--demuxer", "section5", "-i", src, "-o", dest])
        else:
            call([exe, "--rawvideo", "-o", dest, src])
        decoded = dest.read_bytes()
        if mono and exe == a.aomdec:
            neutral = (1 << (depth-1)).to_bytes(1 if depth == 8 else 2, 'little')
            extra = decoded[len(recon):]
            assert extra == neutral * (len(extra)//len(neutral)), "invalid monochrome padding"
            decoded = decoded[:len(recon)]
        assert decoded == recon, f"{exe} reconstruction mismatch at depth {depth}"


def check_container(a, out, csp):
    proc = subprocess.run([a.warden, '-s', 'avif', out], capture_output=True, text=True)
    if not proc.returncode:
        return
    # Warden v37 reads the two OBU bits but forgets to assign chroma_sample_position
    # to its comparison structure in src/utils/av1_utils.cpp. Independently verify
    # both values and accept only this exact discrepancy; all other failures are fatal.
    errors = [s for s in proc.stdout.splitlines() if '] Error:' in s]
    if not csp or len(errors) != 1 or not errors[0].startswith('[avif][Rule #5] Error:'):
        raise ValueError(proc.stdout)
    fields = re.findall(r'\b(seq_profile|seq_level_idx_0|seq_tier_0|high_bitdepth|twelve_bit|mono_chrome|'
                        r'chroma_subsampling_x|chroma_subsampling_y|chroma_sample_position)=(\d+)', proc.stdout)
    box, seq = dict(fields[:9]), dict(fields[9:])
    if len(fields) != 18 or box.get('chroma_sample_position') != str(csp) or seq.get('chroma_sample_position') != '0':
        raise ValueError(proc.stdout)
    seq['chroma_sample_position'] = str(csp)
    trace = subprocess.run(['ffmpeg','-nostdin','-v','verbose','-i',out,'-c:v','copy','-bsf:v','trace_headers',
                            '-f','null','-'], capture_output=True, text=True, check=True).stderr
    if box != seq or not re.search(r'chroma_sample_position\s+[01]{2} = '+str(csp)+r'\b',trace):
        raise ValueError('av1C / sequence header mismatch')
    print(f'Warden v37 Rule 5 cross-checked via FFmpeg, chroma_sample_position={csp}', flush=True)


def raw_case(a, folder, engine, fmt, depth, w, h, q, alpha, limited, finalists=1, identity=False, pool=0):
    rng = np.random.default_rng(392 + depth)
    dtype = np.uint8 if depth == 8 else np.dtype('<u2')
    def plane(x, y):
        samples = rng.integers(0, 1 << depth, (y, x), dtype=dtype)
        samples[:, ::4] = 0
        samples[:, 1::4] = (1 << depth)-1
        return samples.tobytes()
    raw = plane(w, h)
    if fmt != '400':
        for _ in range(2):
            raw += plane((w+1)//2,(h+1)//2) if fmt == '420' else plane(w,h)
    src = folder/'s.yuv'
    src.write_bytes(raw)
    name = f'{fmt}-{depth}-{w}x{h}-q{q}-{engine}-f{finalists}-rgb{int(identity)}-pool{pool}'
    out, rec, obu = (folder/(name+s) for s in ('.avif','.rec','.obu'))
    argv = [a.bin, '--raw',src,'--size',f'{w}x{h}', '--depth',depth,'--format',fmt,'--qindex',q,
            '--engine',engine,'--finalists',finalists,'--output',out,'--obu',obu]
    if pool:
        assert q == 0
        argv += ['--output-batch',pool]
    else:
        argv += ['--dump-recon',rec]
    if fmt == '420':
        argv += ['--chroma-position',2]
    argv += ['--range','limited' if limited else 'full','--cicp','1/13/0' if identity else '9/16/9' if depth>8 else '1/13/6']
    if depth>8:
        argv += ['--clli','1000/400']
    ap = b''
    if alpha:
        ap = plane(w,h)
        (folder/'alpha').write_bytes(ap)
        argv += ['--alpha', folder/'alpha']
    report = json.loads(call(argv))
    if pool:
        assert report['output_pool_images'] == 1 and report['entropy_batch_ms'] > 0
    color, aux, err = avif_items(out.read_bytes())
    assert not err and color == obu.read_bytes(), (name,err)
    assert bool(aux)==alpha
    if depth>8:
        assert b'clli'+struct.pack('>HH',1000,400) in out.read_bytes(), "HDR content light levels"
    r = raw + ap if pool else rec.read_bytes()
    assert len(r)==len(raw)+len(ap)
    if q==0:
        assert r[:len(raw)]==raw, name+' lossless primary'
    decoders(a,folder,color,r[:len(raw)],depth,fmt=='400')
    if alpha:
        assert ap==r[len(raw):], name+' alpha'
        decoders(a,folder,aux,ap,depth,True)
    if a.warden:
        check_container(a,out,2 if fmt == '420' else 0)
    return out.read_bytes()


def png_batch(a, folder, engine):
    rng = np.random.default_rng(5)
    x = rng.integers(0,256,(27,33,4),dtype=np.uint8)
    x[:,::3,3]=0  # hidden RGB must survive
    image=Image.fromarray(x)
    src=folder/'rgba.png'
    icc = ImageCms.ImageCmsProfile(ImageCms.createProfile('sRGB')).tobytes()
    exif = Image.Exif()
    exif[270] = 'archive gate'
    exif[274] = 6
    text=PngImagePlugin.PngInfo()
    xmp='<x:xmpmeta xmlns:x="adobe:ns:meta/">archive-gate</x:xmpmeta>'
    text.add_itxt('XML:com.adobe.xmp',xmp)
    image.save(src,icc_profile=icc,exif=exif,pnginfo=text)
    # cICP and an embedded ICC may coexist in a PNG.
    mastering=struct.pack('>8H2I',35400,14600,8500,39850,6550,2300,15635,16450,40000000,5)
    def chunk(name,data):
        return struct.pack('>I',len(data))+name+data+struct.pack('>I',zlib.crc32(name+data))
    blob=src.read_bytes()
    hdr=chunk(b'mDCV',mastering)+chunk(b'cLLI',struct.pack('>II',10000000,4000000))
    src.write_bytes(blob[:33]+chunk(b'cICP',bytes((1,13,0,1)))+hdr+blob[33:])
    jobs=[dict(id=i,source=src.name,output=f'm-{engine}-{i}.avif',width=33,height=27) for i in (80,1,52)]
    man=folder/'manifest.json'
    man.write_text(json.dumps({'jobs':jobs}))
    args=[a.bin,'--manifest',man,'--engine',engine,'--lossless','--verify','--batch',3]
    rows=list(map(json.loads,call(args).splitlines()))
    assert [r['id'] for r in rows]==[r['id'] for r in jobs] and all(r['ok'] for r in rows)
    coded=[(folder/j['output']).read_bytes() for j in jobs]
    assert coded[0]==coded[1]==coded[2]
    single=folder/('single-'+engine+'.avif')
    call([a.bin,'--png',src,'--engine',engine,'--lossless','--output',single])
    assert single.read_bytes()==coded[0]
    assert b'mdcv'+mastering[4:12]+mastering[:4]+mastering[12:] in coded[0]
    assert b'clli'+struct.pack('>HH',1000,400) in coded[0]
    assert exif.tobytes()[6:] in coded[0], "embedded Exif including its original orientation"
    assert all(not r['ok'] for r in map(json.loads, call(args,False).splitlines()))
    if a.avifdec:
        dest=folder/('decoded-'+engine+'.png')
        call([a.avifdec,'--codec','dav1d',single,dest])
        with Image.open(dest) as im:
            assert np.array_equal(np.array(im),x), "RGB/alpha roundtrip"
            assert im.info['icc_profile']==icc
            assert im.getexif()[270]=='archive gate'
            assert im.info['XML:com.adobe.xmp']==xmp
    jobs[1]['source']='missing.png'
    for j in jobs:
        j['output']='partial-'+j['output']
    man.write_text(json.dumps({'jobs':jobs}))
    partial=[(r['id'],r['ok']) for r in map(json.loads,call(args,False).splitlines())]
    assert partial==[(80,True),(1,False),(52,True)]
    if engine == 'full':
        # Feed separate input groups to the same output pool, including an
        # unreadable source. HDR, ICC, Exif, XMP and alpha travel in the prefix.
        for j in jobs:
            j['output'] = f'pooled-{j["id"]}.avif'
        man.write_text(json.dumps({'jobs':jobs}))
        args=[a.bin,'--manifest',man,'--engine',engine,'--qindex',40,'--batch',1,'--output-batch',2]
        rows=list(map(json.loads,call(args,False).splitlines()))
        assert [(r['id'],r['ok']) for r in rows]==[(80,True),(1,False),(52,True)]
        assert [r['disk_batch_jobs'] for r in rows]==[3,3,3]
        files=[folder/jobs[i]['output'] for i in (0,2)]
        reference=folder/'unpooled.avif'
        call([a.bin,'--png',src,'--engine',engine,'--qindex',40,'--output',reference])
        for file, row in zip(files, (rows[0],rows[2])):
            assert file.read_bytes()==reference.read_bytes()
            assert row['output_pool_images']==2 and row['output_pool_bytes']==sum(p.stat().st_size for p in files)


def main():
    parser=argparse.ArgumentParser()
    for k in ['bin','dav1d','aomdec','avifdec','warden','replay']:
        parser.add_argument('--'+k,required=k in ('bin','dav1d','aomdec'))
    parser.add_argument('--full',action='store_true')
    parser.add_argument('--large-only',action='store_true',help='run a 3841x2161 10-bit 4:4:4 full-search reconstruction check')
    a=parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        directory=Path(tmp)
        if a.large_only:
            stream=raw_case(a,directory,'full','444',10,3841,2161,72,False,True)
            print(f'3841x2161 10-bit 4:4:4: two decoder reconstructions match, {len(stream)} AVIF bytes')
            return
        cases=[('444',8,1,1,0,False,False),('420',8,7,5,71,False,True),
               ('444',8,65,41,39,True,False),('400',8,16,17,0,True,True),
               ('444',10,39,67,40,True,False),('420',10,17,9,0,False,True),
               ('400',10,13,17,0,False,True),('444',12,35,21,0,True,False),
               ('420',12,19,11,89,True,True),('400',12,17,33,37,False,True),
               ('444',12,4101,9,24,False,False),('444',12,28,27,255,False,False),
               ('444',10,47,31,1,False,False),('420',8,127,63,128,True,False)]
        for case in cases:
            cpu=raw_case(a,directory,'fixed8-reference',*case)
            gpu=raw_case(a,directory,'fixed8-cuda',*case)
            assert cpu==gpu, f"CPU/CUDA decision drift: {case}"
            if a.full or case[1]==12:
                reference = raw_case(a,directory,'full',*case)
                if case[1]<12 and case[4]==0:
                    assert raw_case(a,directory,'full',*case,pool=256) == reference
            print('pass',case,flush=True)
        for engine in ['fixed8-cuda']+(['full'] if a.full else []):
            png_batch(a,directory,engine)
        opaque=directory/'opaque.png'
        Image.new('RGBA',(19,23),(75,43,201,255)).save(opaque)
        output=directory/'opaque.avif'
        call([a.bin,'--png',opaque,'--lossless','--output',output])
        _,aux,err=avif_items(output.read_bytes())
        assert not err and aux, 'explicit opaque alpha plane was discarded'
        decoders(a,directory,aux,bytes([255])*19*23,8,True)
        for engine in ['fixed8-cuda','full']:
            raw_case(a,directory,engine,'444',12,37,19,0,True,False,identity=True)
        raw_case(a,directory,'full','444',12,23,37,57,False,False,finalists=2)
        if a.full:
            lossless_tile = ('444', 10, 4101, 9, 0, True, False)
            assert raw_case(a,directory,'full',*lossless_tile,pool=256) == raw_case(a,directory,'full',*lossless_tile)
            reference=raw_case(a,directory,'full','444',8,4101,17,48,False,False)
            pooled=directory/'multitile-pooled.avif'
            call([a.bin,'--raw',directory/'s.yuv','--size','4101x17','--qindex',48,
                  '--engine','full','--output-batch',256,'--output',pooled])
            assert pooled.read_bytes()==reference
            # Both images round to the same 10-bit partition guide. The 12-bit
            # closed loop must see the original code values when forming residuals.
            reconstructions=[]
            for value in (1536,1537):
                source=directory/f'native-{value}.raw'
                plane=np.full((3,49,65),value,dtype='<u2')
                source.write_bytes(plane.tobytes())
                out,rec=directory/f'native-{value}.avif',directory/f'native-{value}.rec'
                call([a.bin,'--raw',source,'--size','65x49','--depth',12,'--qindex',1,
                      '--engine','full','--output',out,'--dump-recon',rec])
                reconstructions.append(rec.read_bytes())
            assert reconstructions[0]!=reconstructions[1], 'native low bits did not reach the lossy quantizer'
            for depth in (8,12):
                primary=raw_case(a,directory,'full','444',depth,29,37,0,True,False)
                exhaustive=raw_case(a,directory,'full','444',depth,29,37,0,True,False,finalists=2)
                for base,selected in zip(avif_items(primary)[:2],avif_items(exhaustive)[:2]):
                    assert len(selected)<=len(base)
        gray=directory/'gray.png'
        pixels=np.arange(221,dtype=np.uint8).reshape(13,17)
        Image.fromarray(pixels).save(gray)
        rec=directory/'gray.rec'
        call([a.bin,'--png',gray,'--lossless','--engine','fixed8-cuda','--output',directory/'gray.avif','--dump-recon',rec])
        assert rec.read_bytes()==pixels.tobytes()
        wide=directory/'wide.png'
        Image.fromarray(pixels.astype('uint16')*257).save(wide)
        bad=directory/'unsupported.avif'
        call([a.bin,'--png',wide,'--engine','fixed8-cuda','--lossless','--output',bad],False)
        assert not bad.exists()
        invalid=directory/'out-of-range.raw'
        invalid.write_bytes(struct.pack('<3H',1024,0,0))
        call([a.bin,'--raw',invalid,'--size','1x1','--depth',10,'--engine','fixed8-cuda','--output',bad],False)
        animation=directory/'animation.png'
        Image.new('RGB',(6,7),'red').save(animation,save_all=True,append_images=[Image.new('RGB',(6,7),'blue')])
        call([a.bin,'--png',animation,'--engine','fixed8-cuda','--output',bad],False)
        assert not bad.exists()
        print('batch, metadata, finalists, native 12-bit GBR, grayscale and lossless RGBA pass',flush=True)


if __name__=='__main__':
    main()
