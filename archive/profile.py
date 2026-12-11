"""Measure fresh process and steady-state batches on the same canonical input planes."""
import argparse
import concurrent.futures
import io
import itertools
import json
from pathlib import Path
import resource
import shutil
import statistics
import subprocess
import tempfile
import threading
import time

from PIL import Image, ImageCms, ImageOps
import numpy as np
from benchmark import decode, planes_from_rgb, rgb_from_planes


def aom_command(binary, source, output, quantizer, threads):
    return [binary, '--quiet', '--obu', '--usage=2', '--limit=1', '--lag-in-frames=0', '--end-usage=q',
            '--tune=iq', '--profile=1', '--cpu-used=2', f'--cq-level={quantizer}', f'--threads={threads}',
            '--color-primaries=bt709', '--transfer-characteristics=srgb', '--matrix-coefficients=bt601',
            '-o', output, source]


def quality_match(a, folder, yuv, w, h):
    reference, decoded = folder/'reference.png', folder/'decoded.png'
    rgb_from_planes(yuv).save(reference)
    def score(path):
        return score_stream(a.metric, reference, decoded, path, w, h)
    output = folder/'quality.avif'
    subprocess.run([a.bin, '--engine', 'full', '--raw', folder/'in.raw', '--size', f'{w}x{h}',
                    '--qindex', str(a.qindex), '--output', output], check=True, stdout=subprocess.PIPE)
    target = score(output)
    scores = {}
    def measure(q):
        if q not in scores:
            path = folder/'quality.obu'
            subprocess.run(aom_command(a.aomenc, folder/'in.y4m', path, q, 1),
                           check=True, stderr=subprocess.PIPE)
            scores[q] = score(path)
        return scores[q]
    center = min(63, a.qindex//4)
    measure(center)
    low = high = center
    step = 3
    while low > 0 and measure(low) < target:
        low = max(0, low-step)
        step *= 2
    step = 3
    while high < 63 and measure(high) > target:
        high = min(63, high+step)
        step *= 2
    while high-low > 1:
        mid = (high+low)//2
        if measure(mid) > target:
            low = mid
        else:
            high = mid
    chosen = min(scores, key=lambda q: (abs(scores[q]-target), q))
    for q in (chosen-1, chosen+1):
        if 0 <= q <= 63:
            measure(q)
    chosen = min(scores, key=lambda q: (abs(scores[q]-target), q))
    return chosen, dict(target_ssimulacra2=target, aom_ssimulacra2=scores[chosen],
                        aom_cq=chosen, aom_cq_scores=scores, tolerance=0.5,
                        matched=abs(scores[chosen]-target) <= 0.5)


def score_stream(metric, reference, decoded, path, w, h):
    rgb_from_planes(decode(path, w, h)).save(decoded)
    return float(subprocess.check_output([metric, reference, decoded]))


def measured_process(cmd, telemetry):
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    peak_rss, vram, utilization = [], [], []
    done = threading.Event()
    smi = shutil.which('nvidia-smi') if telemetry else None
    def sample():
        while not done.is_set():
            try:
                for line in Path(f'/proc/{proc.pid}/status').read_text().splitlines():
                    if line.startswith('VmHWM:'):
                        peak_rss.append(int(line.split()[1])*1024)
                        break
            except FileNotFoundError:
                break
            if smi:
                for query in ('--query-compute-apps=pid,used_gpu_memory', '--query-gpu=utilization.gpu'):
                    poll = subprocess.run([smi, query, '--format=csv,noheader,nounits'], capture_output=True, text=True)
                    if poll.returncode:
                        continue
                    for row in poll.stdout.splitlines():
                        fields = list(map(str.strip, row.split(',')))
                        if len(fields) == 2 and fields[0] == str(proc.pid) and fields[1].isdigit():
                            vram.append(int(fields[1])*1024**2)
                        if len(fields) == 1 and fields[0].isdigit():
                            utilization.append(int(fields[0]))
            done.wait(.10)
    worker = threading.Thread(target=sample)
    worker.start()
    try:
        stdout, stderr = proc.communicate()
    finally:
        done.set()
        worker.join()
    if proc.returncode:
        raise RuntimeError(str(stdout[-800:])+str(stderr[-800:]))
    meters = dict(sampled_host_hwm_bytes=max(peak_rss, default=None))
    if smi:
        meters.update(sampled_process_device_peak_bytes=max(vram, default=None),
                      whole_device_util_median_pct=statistics.median(utilization) if utilization else None,
                      whole_device_util_samples=len(utilization))
    return stdout, meters


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--bin',type=Path,required=True)
    p.add_argument('--image',type=Path,required=True)
    p.add_argument('--aomenc',type=Path)
    p.add_argument('--aom-layouts',default='1x1,1x6,1x12,2x3,4x2,6x1',
                   help='libaom threads x concurrent processes, comma-separated')
    p.add_argument('--aom-mux',type=Path,help='package each timed libaom output as a complete AVIF')
    p.add_argument('--engines',default='fixed8-reference,fixed8-cuda,full')
    p.add_argument('--batches',default='1,2,4,8')
    p.add_argument('--count',type=int,default=16)
    p.add_argument('--output-batch',type=int,default=0,help='compressed output pool target')
    p.add_argument('--warm-batches',type=int,default=10,help='minimum number of timed warm batches per configuration')
    p.add_argument('--size',type=int)
    p.add_argument('--out',type=Path,required=True)
    p.add_argument('--qindex',type=int,default=48)
    p.add_argument('--aom-cq',type=int)
    p.add_argument('--metric',type=Path,help='match aomenc CQ to full-search SSIMULACRA2 on the measured image')
    p.add_argument('--telemetry',action='store_true',help='also sample nvidia-smi; run separately for timing')
    a=p.parse_args()
    if a.metric and (not a.aomenc or a.aom_cq is not None):
        p.error('--metric requires --aomenc and selects its own CQ')
    batches=[int(value) for value in a.batches.split(',')]
    try:
        layouts=[tuple(map(int,s.split('x'))) for s in a.aom_layouts.split(',')]
        if any(len(v)!=2 or min(v)<1 for v in layouts): raise ValueError()
    except ValueError:
        p.error('invalid --aom-layouts')
    if a.count<1 or a.warm_batches<1 or a.output_batch<0 or any(b<1 for b in batches):
        p.error('count, batch size and warm-batches must be positive')
    with Image.open(a.image) as im:
        im=ImageOps.exif_transpose(im)
        if im.info.get('icc_profile'):
            im=ImageCms.profileToProfile(im,ImageCms.ImageCmsProfile(io.BytesIO(im.info['icc_profile'])),
                                         ImageCms.createProfile('sRGB'),outputMode='RGB')
        if a.size: im.thumbnail((a.size,a.size))
        yuv=planes_from_rgb(np.array(im.convert('RGB')))
    _,h,w=yuv.shape
    stats=[]
    def record(**row):
        row.update(w=w,h=h,qindex=a.qindex)
        stats.append(row)
        a.out.write_text(json.dumps(stats,indent=2)+'\n')
        print(row,flush=True)
    with tempfile.TemporaryDirectory() as tmp:
        t=Path(tmp)
        (t/'in.raw').write_bytes(yuv.tobytes())
        y4m=t/'in.y4m'
        y4m.write_bytes(f'YUV4MPEG2 W{w} H{h} F1:1 Ip A1:1 C444 XCOLORRANGE=FULL\nFRAME\n'.encode()+yuv.tobytes())
        cq = a.qindex//4 if a.aom_cq is None else a.aom_cq
        if a.metric:
            cq, calibration = quality_match(a, t, yuv, w, h)
            record(engine='calibration', **calibration)
        for engine in filter(None,a.engines.split(',')):
            identity=None
            for batch in batches:
                outer_target=max(batch,a.output_batch)
                count=max(a.count,outer_target*(1+a.warm_batches))
                count=(count+outer_target-1)//outer_target*outer_target
                jobs=[dict(id=i,source='in.raw',output=f'{engine}-{batch}-{i}.avif',
                           input_format='raw',width=w,height=h) for i in range(count)]
                manifest=t/'m.json'
                manifest.write_text(json.dumps({'jobs':jobs}))
                cmd=[a.bin,'--manifest',manifest,'--engine',engine,'--batch',str(batch),'--qindex',str(a.qindex)]
                if a.output_batch:
                    cmd.extend(['--output-batch', str(a.output_batch)])
                cpu0=resource.getrusage(resource.RUSAGE_CHILDREN)
                begin=time.perf_counter()
                stdout, meters=measured_process(cmd, a.telemetry and engine!='fixed8-reference')
                e2e=time.perf_counter()-begin
                cpu1=resource.getrusage(resource.RUSAGE_CHILDREN)
                rows=list(map(json.loads,stdout.splitlines()))
                assert len(rows)==count and all(r['ok'] for r in rows)
                for job in jobs:
                    path=t/job['output']
                    data=path.read_bytes()
                    if identity is None: identity=data
                    assert identity==data, 'result depends on batch'
                    path.unlink()
                groups=[(ms, len(list(group))) for ms,group in itertools.groupby(rows,key=lambda r:r['batch_end_to_end_ms'])]
                first_count=max(groups[0][1],rows[0].get('output_pool_images',0))
                warm_rows=rows[first_count:]
                warm_stages=[ms for ms,_ in itertools.groupby(warm_rows,key=lambda r:r['batch_end_to_end_ms'])]
                first_ms=groups[0][0]
                if 'batch_completed_ms' in rows[0]:
                    first_ms=rows[first_count-1]['batch_completed_ms']
                    steady=(rows[-1]['batch_completed_ms']-first_ms)/1000
                else:
                    steady=sum(warm_stages)/1000
                rate=(count-first_count)/steady if steady > 0 else 0
                record(engine=engine,batch=batch,count=count,warm_batches=len(warm_stages),
                       observed_outer_batch_sizes=sorted({n for _,n in groups}),
                       observed_search_batch_sizes=sorted({r['search_batch_images'] for r in rows if 'search_batch_images' in r}),
                       observed_output_pool_sizes=sorted({r['output_pool_images'] for r in rows if r.get('output_pool_images')}),
                       process_s=e2e,process_images_s=count/e2e,
                       first_batch_ms=first_ms,steady_images_s=rate,steady_mpix_s=rate*w*h/1e6,
                       warm_batch_p50_ms=statistics.median(warm_stages),warm_batch_p95_ms=np.percentile(warm_stages,95),
                       cpu_seconds=cpu1.ru_utime+cpu1.ru_stime-cpu0.ru_utime-cpu0.ru_stime,
                       reported_batch_device_bytes=max(r['device_workspace_bytes'] for r in rows),
                       search_batch_ms=statistics.median(r['search_batch_ms'] for r in warm_rows),
                       writer_image_ms=statistics.median(r['writer_ms'] for r in warm_rows),
                       mux_image_ms=statistics.median(r['mux_ms'] for r in warm_rows),avif_bytes=len(identity),
                       **{k:statistics.median(r.get(k,0.) for r in warm_rows) for k in
                          ('analysis_batch_ms','partition_batch_ms','recon_batch_ms','download_batch_ms','entropy_batch_ms')}, **meters)
        if a.aomenc:
            n=max(12,a.count)
            cpu_scores={}
            for threads,workers in layouts:
                comparison={}
                if a.metric:
                    if threads not in cpu_scores:
                        check_path=t/'verify-threads.obu'
                        subprocess.run(aom_command(a.aomenc,y4m,check_path,cq,threads),
                                       check=True,stderr=subprocess.PIPE)
                        cpu_scores[threads]=score_stream(a.metric,t/'reference.png',t/'decoded.png',check_path,w,h)
                    comparison=dict(ssimulacra2=cpu_scores[threads],quality_matched=abs(
                        cpu_scores[threads]-calibration['target_ssimulacra2'])<=calibration['tolerance'])
                def one(i):
                    dest=t/f'ref-{i}.obu'
                    cmd=aom_command(a.aomenc,y4m,dest,cq,threads)
                    subprocess.run(cmd,check=True,stderr=subprocess.PIPE)
                    obu_size=dest.stat().st_size
                    avif_size=None
                    if a.aom_mux:
                        file=dest.with_suffix('.avif')
                        subprocess.run([a.aom_mux,dest,file],check=True,stderr=subprocess.PIPE)
                        avif_size=file.stat().st_size
                        file.unlink()
                    dest.unlink()
                    return obu_size,avif_size
                start=time.perf_counter()
                with concurrent.futures.ThreadPoolExecutor(workers) as pool:
                    sizes=list(pool.map(one,range(n)))
                wall=time.perf_counter()-start
                if len(set(sizes)) != 1:
                    raise ValueError('libaom output size changed across identical jobs')
                record(engine='aom2',aom_cq=cq,threads=threads,workers=workers,count=n,process_s=wall,
                       process_images_s=n/wall,obu_bytes=sizes[0][0],avif_bytes=sizes[0][1],**comparison)


if __name__=='__main__':
    main()
