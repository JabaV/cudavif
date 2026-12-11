"""Prepare deterministic SDR RD crops from the upstream CC-BY photo manifest plus generated stress images."""
import argparse
import csv
import hashlib
from pathlib import Path

import numpy as np
from PIL import Image, ImageCms, ImageDraw, ImageOps
from io import BytesIO


def procedural(kind, seed, w, h):
    rng=np.random.default_rng(seed)
    y,x=np.mgrid[:h,:w]
    if kind=='noise':
        a=rng.normal(0, 35, (h,w,1)) + 80 + 80*np.sin(x[None,:,:]/40).transpose(1,2,0)
        return Image.fromarray((a+rng.uniform(-12,12,(h,w,3))).clip(0,255).astype('uint8'))
    if kind in ('gradient','texture'):
        a=(x+2*y)/(w+2*h)
        if kind=='texture':
            a=.5+.18*np.sin(x*.61+y*.33)+.2*np.sin(np.hypot(x-w*.4,y-h*.62)*.7)+.09*np.cos(x*y*.02+seed)
        rgb=np.stack((a, a**1.3, .13+.82*a),axis=-1)
        return Image.fromarray(np.uint8(np.clip(rgb,0,1)*255))
    scale=3
    im=Image.new('RGB',(w*scale,h*scale),(245,241,227))
    draw=ImageDraw.Draw(im)
    for i in range(45 if kind=='lines' else 21):
        pts=[(int(rng.uniform(-.15,1.15)*w*scale),int(rng.uniform(-.15,1.15)*h*scale)) for _ in range(4)]
        if kind=='lines':
            draw.line(pts,fill=(22+i%17,33,78+i%21),width=1+i%4)
        else:
            draw.polygon(pts,fill=tuple(int(v) for v in rng.integers(30,238,3)),outline=(35,35,51),width=2*scale)
    return im.resize((w,h),Image.Resampling.LANCZOS)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--images',type=Path,required=True)
    p.add_argument('--photo-manifest',type=Path,default=Path(__file__).resolve().parents[1]/'bench/openimages_v4_validation_100.csv')
    p.add_argument('--out',type=Path,required=True)
    p.add_argument('--illustrations',type=Path,help='original PNGs from archive/illustrations.csv')
    p.add_argument('--size',type=int,default=193)
    p.add_argument('--frames-out',type=Path,help='also save six complete validation photographs at original resolution')
    a=p.parse_args()
    a.out.mkdir(parents=True,exist_ok=True)
    rows=[]
    frames=[]
    if a.frames_out:
        a.frames_out.mkdir(parents=True, exist_ok=True)
    def put(id,im,tag,split,source_sha,folder=a.out,records=rows):
        path=folder/(id+'.png')
        clean=Image.fromarray(np.array(im.convert('RGB')))
        clean.save(path)
        records.append([id,path.name,tag,split,source_sha,hashlib.sha256(clean.tobytes()).hexdigest()])
    def split(i):
        return 'holdout' if i%4==3 else 'dev'
    with a.photo_manifest.open() as f:
        photos=sorted(csv.DictReader(f),key=lambda r:r['image_id'])
    for i,row in enumerate(photos):
        id=row['image_id']
        path=a.images/(id+'.jpg')
        digest=hashlib.sha256(path.read_bytes()).hexdigest()
        if digest!=row['sha256']: raise ValueError(f'photo checksum: {path}')
        with Image.open(path) as photo:
            im=ImageOps.exif_transpose(photo)
            if im.info.get('icc_profile'):
                im=ImageCms.profileToProfile(im,ImageCms.ImageCmsProfile(BytesIO(im.info['icc_profile'])),
                                             ImageCms.createProfile('sRGB'),outputMode='RGB')
            w,h=im.size
            cx,cy=min(a.size,w),min(a.size*3//4+1,h)
            x,y=(w-cx)//2,(h-cy)//2
            put(id,im.crop((x,y,x+cx,y+cy)), 'photo',split(i) if i>=4 else 'dev',digest)
            if a.frames_out and i in (7,23,39,55,71,87):
                put(id,im,'photo','holdout',digest,a.frames_out,frames)
    for tag in ('illustration','lines','gradient','texture','noise'):
        for i in range(12):
            seed=87121+i*93
            w,h=a.size-i%5, a.size*3//4+1+i%7
            put(f'{tag}-{i:02}',procedural(tag,seed,w,h),tag,split(i),'generated-'+str(seed))
    if a.illustrations:
        with Path(__file__).with_name('illustrations.csv').open() as f:
            for row in csv.DictReader(f):
                source=a.illustrations/row['file']
                digest=hashlib.sha256(source.read_bytes()).hexdigest()
                if digest!=row['sha256']: raise ValueError(f'illustration checksum: {source}')
                with Image.open(source) as art:
                    rgba=art.convert('RGBA')
                    if art.info.get('icc_profile'):
                        profile=ImageCms.ImageCmsProfile(BytesIO(art.info['icc_profile']))
                        rgb=ImageCms.profileToProfile(rgba.convert('RGB'),profile,ImageCms.createProfile('sRGB'))
                        rgb.putalpha(rgba.getchannel('A'))
                        rgba=rgb
                    background=Image.new('RGBA',rgba.size,(127,127,127,255))
                    image=Image.alpha_composite(background,rgba).convert('RGB')
                    image.thumbnail((a.size,a.size),Image.Resampling.LANCZOS)
                    put(row['image_id'],image,'anime','holdout',digest)
    header=['id','path','tag','split','source_sha256','pixels_sha256']
    if a.frames_out:
        with (a.frames_out/'full.csv').open('w',newline='') as f:
            writer=csv.writer(f);writer.writerow(header);writer.writerows(frames)
    for mode in ('all','holdout','dev','pilot'):
        selected=[r for r in rows if mode=='all' or r[3]==mode]
        if mode=='pilot':
            selected=rows[:4]+[next(r for r in rows if r[2]==k) for k in ('illustration','lines','gradient','texture','noise')]
        with (a.out/(mode+'.csv')).open('w',newline='') as f:
            writer=csv.writer(f);writer.writerow(header);writer.writerows(selected)
        print(mode,len(selected))


if __name__=='__main__':
    main()
