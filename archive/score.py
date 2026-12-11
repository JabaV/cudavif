"""Summarize per-image BD-rate against fixed libaom anchors without extrapolation."""
import argparse
import collections
import csv
import json
from pathlib import Path

import numpy as np
from benchmark import bd_rate


def summarize(rows):
    valid=[r for r in rows if r['bd'] is not None]
    if not valid:
        return dict(images=0,missing=len(rows))
    logs=np.array([np.log1p(r['bd']['percent']/100) for r in valid])
    rng=np.random.default_rng(9382)
    sampled=rng.choice(logs,(5000,len(logs)),replace=True)
    interval=100*np.expm1(np.quantile(sampled.mean(axis=1),[.025,.975]))
    return dict(images=len(valid),missing=len(rows)-len(valid),percent=float(100*np.expm1(logs.mean())),
                ci95=list(interval))


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('points',type=Path)
    p.add_argument('--out',type=Path,required=True)
    p.add_argument('--rate',choices=('payload','avif'),default='payload')
    p.add_argument('--require-quality',action='store_true')
    p.add_argument('--manifest',type=Path,default=Path(__file__).parent/'benchmarks/holdout.csv',
                   help='expected release corpus; optionally includes source_planes_sha256')
    p.add_argument('--performance',type=Path,help='output of profile.py with quality calibration')
    p.add_argument('--require-archive',action='store_true',help='require both quality and matched throughput')
    a=p.parse_args()
    if a.require_archive and not a.performance:
        p.error('--require-archive requires --performance')
    with a.manifest.open(newline='') as f:
        expected={r['id']:r for r in csv.DictReader(f)}
    data=collections.defaultdict(list)
    for line in a.points.read_text().splitlines():
        r=json.loads(line)
        if not r.get(a.rate):
            p.error(f"missing {a.rate} measurement for {r['image']}, {r['codec']} q={r['q']}")
        r.setdefault('ssim_y',float('nan'))
        r['neg_butteraugli']=-r['butteraugli'] if 'butteraugli' in r else float('nan')
        data[r['image'],r['codec']].append(r)
    codecs=sorted({c for _,c in data if c.startswith('aom')})
    result={}
    for codec in codecs:
        result[codec]={}
        for metric in ('ssimulacra2','neg_butteraugli','ssim_y'):
            curves=[]
            for (img,c),rows in list(data.items()):
                if c!=codec: continue
                curves.append(dict(image=img,tag=rows[0]['tag'],bd=bd_rate(rows,data[img,'cuda'],metric,a.rate)))
            classes={tag:summarize([r for r in curves if r['tag']==tag]) for tag in sorted({r['tag'] for r in curves})}
            result[codec][metric]=dict(overall=summarize(curves),classes=classes)
    if 'aom0' not in result:
        p.error('release scores require aom0 anchor points')
    primary=result['aom0']['ssimulacra2']
    complete=set(expected)=={img for img,c in data if c=='cuda'}
    for img,source in expected.items():
        for codec in ('cuda','aom0'):
            rows=data.get((img,codec),[])
            complete &= sorted(r['q'] for r in rows)==[4,8,12,16,20,24]
            complete &= all(r['tag']==source['tag'] and (not source.get('source_planes_sha256') or
                            r['source_planes_sha256']==source['source_planes_sha256']) for r in rows)
    valid=complete and primary['overall'].get('ci95',[float('inf')]*2)[1]<=2 and primary['overall']['missing']==0
    valid=valid and all(c.get('percent',float('inf'))<=5 for c in primary['classes'].values())
    report=dict(metric='SSIMULACRA2 on decoded SDR images',rate='complete AVIF bytes' if a.rate=='avif' else 'color AV1 payload bytes',bootstrap_seed=9382,
                expected_images=len(expected),complete_release_corpus=complete,quality_gate=bool(valid),anchors=result)
    if a.performance:
        timing=json.loads(a.performance.read_text())
        gpu=[r for r in timing if r['engine']=='full']
        cpu=[r for r in timing if r['engine']=='aom2' and r.get('quality_matched')]
        calibrated=any(r['engine']=='calibration' and r.get('matched') for r in timing)
        if gpu and cpu and calibrated:
            fastest_gpu=max(gpu,key=lambda r:r['process_images_s'])
            fastest_cpu=max(cpu,key=lambda r:r['process_images_s'])
            speed=fastest_gpu['process_images_s']/fastest_cpu['process_images_s']
            report.update(throughput_ratio=speed, gpu_batch=fastest_gpu['batch'],
                          gpu_process_images_s=fastest_gpu['process_images_s'],
                          cpu_process_images_s=fastest_cpu['process_images_s'],
                          cpu_workers=fastest_cpu['workers'],cpu_threads=fastest_cpu['threads'],
                          throughput_gate=speed>=2.)
        else:
            report.update(throughput_ratio=None,throughput_gate=False)
        report['archive_gate']=bool(valid and report['throughput_gate'])
    a.out.write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(primary,indent=2))
    if a.require_quality and not valid: raise SystemExit(1)
    if a.require_archive and not report['archive_gate']: raise SystemExit(1)


if __name__=='__main__':
    main()
