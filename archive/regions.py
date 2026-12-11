"""Export corresponding SDR detail crops from the source and two independently decoded bitstreams."""
import argparse
import csv
import json
from pathlib import Path
import tempfile

import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
import numpy as np
from PIL import Image
from benchmark import decode, planes_from_rgb, rgb_from_planes, run


def main():
    p=argparse.ArgumentParser(description=__doc__)
    for key in ('manifest','points','archive','aomenc','out'):
        p.add_argument('--'+key,type=Path,required=True)
    a=p.parse_args()
    images={r['id']:r for r in csv.DictReader(a.manifest.open())}
    points=[json.loads(row) for row in a.points.read_text().splitlines()]
    ids=['0c73e9f99274d223','lines-03','texture-03','wikipe-tan-head']
    fig,axes=plt.subplots(len(ids),3,figsize=(7.5,9.5),layout='constrained')
    with tempfile.TemporaryDirectory() as tmp:
        t=Path(tmp)
        for index,id in enumerate(ids):
            source=a.manifest.parent/images[id]['path']
            planes=planes_from_rgb(np.array(Image.open(source).convert('RGB')))
            _,h,w=planes.shape
            gpu=next(r for r in points if r['image']==id and r['codec']=='cuda' and r['q']==12)
            anchor=min((r for r in points if r['image']==id and r['codec']=='aom0'),
                       key=lambda r:abs(r['payload']-gpu['payload']))
            (t/'in.raw').write_bytes(planes.tobytes())
            (t/'in.y4m').write_bytes(f'YUV4MPEG2 W{w} H{h} F1:1 Ip A1:1 C444 XCOLORRANGE=FULL\nFRAME\n'.encode()+planes.tobytes())
            avif=t/f'{index}.avif'
            run([a.archive,'--raw',t/'in.raw','--size',f'{w}x{h}','--qindex',48,'--output',avif])
            obu=t/'cpu.obu'
            run([a.aomenc,'--quiet','--obu','--usage=2','--limit=1','--lag-in-frames=0','--end-usage=q',
                 '--tune=iq','--cpu-used=0','--threads=1','--profile=1',f"--cq-level={anchor['q']}",
                 '--color-primaries=bt709','--transfer-characteristics=srgb','--matrix-coefficients=bt601',
                 '-o',obu,t/'in.y4m'])
            decoded=[rgb_from_planes(v) for v in [planes,decode(avif,w,h),decode(obu,w,h)]]
            size=min(w,h,72)
            # Select the same textured region for all columns using only the reference.
            def detail(x,y):
                patch=planes[0,y:y+size,x:x+size].astype(float)
                return np.abs(np.diff(patch,axis=0)).mean()+np.abs(np.diff(patch,axis=1)).mean()
            _,x,y=max((detail(x,y),x,y) for y in range(0,h-size+1,8) for x in range(0,w-size+1,8))
            labels=[f"{images[id]['tag']} · ({x}, {y})",f"{gpu['payload']} B · {gpu['ssimulacra2']:.2f}",
                    f"{anchor['payload']} B · {anchor['ssimulacra2']:.2f}"]
            for col,(im,label) in enumerate(zip(decoded,labels)):
                ax=axes[index,col]
                ax.imshow(np.array(im.crop((x,y,x+size,y+size))),interpolation='nearest')
                ax.set_xticks([]); ax.set_yticks([])
                ax.set_xlabel(label,fontsize=9)
                if index==0:
                    ax.set_title(['Источник','CUDA','libaom cpu-used=0'][col],fontsize=11)
    fig.savefig(a.out,dpi=150)
    plt.close(fig)


if __name__=='__main__':
    main()
