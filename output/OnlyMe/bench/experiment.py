"""Offline test of fixed-enrollment speech extraction. Never opens a microphone.
Run python experiment.py --help. No network I/O. See README for coverage.
"""
import os
for var in ('OPENBLAS_NUM_THREADS', 'OMP_NUM_THREADS', 'MKL_NUM_THREADS','VECLIB_MAXIMUM_THREADS'):
    os.environ[var]='1'
import argparse, csv, hashlib, importlib.util, itertools, json, platform, sys, time
from pathlib import Path
import numpy as np
import onnxruntime as ort
import soundfile as sf
import soxr
from prepare import CACHE, META, WHEEL, check, SC_REV, VL_REV

SR = 16000
N = SR * 8
NAMES = 'ABCD'
HOP = 320                         # scoring mask, not the network hop
FLOOR = 1e-12

def read16(path):
    x, rate = sf.read(str(path), dtype='float32', always_2d=True)
    if not len(x) or x.shape[1] != 1 or not np.all(np.isfinite(x)):
        raise ValueError(f'{path}: supply finite, nonempty mono audio')
    x = x[:,0]
    if rate != SR:
        x = soxr.resample(x, rate, SR, quality='HQ')
    return np.ascontiguousarray(x, dtype=np.float32)

def rms(x):
    return float(np.sqrt(np.mean(np.square(x, dtype=np.float64))))

def db(x):
    return float(20*np.log10(max(float(x),FLOOR)))

def mask(x):
    frames = np.sqrt(np.mean(x.reshape(-1,HOP).astype('float64')**2,axis=1))
    return np.repeat(frames > frames.max()*10**(-35/20), HOP)

def sisdr(x,y):
    """Zero-mean, no fitted time shift. Return None for a silent output."""
    x, y = np.asarray(x,np.float64), np.asarray(y,np.float64)
    x, y = x-x.mean(), y-y.mean()
    if rms(x)<1e-8 or rms(y)<1e-8:
        return None
    s = x*(np.sum(x*y)/np.sum(x*x))
    return db(rms(s)/max(rms(y-s),FLOOR))

def best3(x):
    n = SR*3
    if len(x)<n or not np.isfinite(x).all() or rms(x)<1e-5:
        raise ValueError('Enrollment needs at least 3 seconds of non-silent clean mono speech.')
    # Select one contiguous 3 s window on the clean reference track only.
    c = np.concatenate(([0.0], np.cumsum(x.astype(np.float64)**2)))
    i = int(np.argmax((c[n:]-c[:-n])[::160]))*160
    return np.ascontiguousarray(x[i:i+n], dtype=np.float32)

def build_sources(folder):
    refs,src={},{}
    for k,spec in META['speakers'].items():
        if set(spec['test']) & set(spec['enroll']):
            raise ValueError('enrollment/test overlap')
        for mode in ('enroll','test'):
            x=np.concatenate([read16(folder/f) for f in spec[mode]])
            if mode=='enroll':
                refs[k]=best3(x)
            else:
                if len(x)>N:
                    raise ValueError('test clip too long')
                v=np.pad(x,(0,N-len(x)))
                src[k]=v*(.05/rms(v[mask(v)]))
    return refs,src

def noise():
    rng = np.random.default_rng(14600)
    t = np.arange(N)/SR
    f = np.fft.rfftfreq(N,1/SR)
    z = np.fft.irfft(np.fft.rfft(rng.standard_normal(N))/(1+(f/900.)**2))
    z += 0.1*np.sin(2*np.pi*120*t)
    for i in rng.integers(0, N-320, 32):
        z[i:i+320] += 2.3*rng.standard_normal(320)*np.exp(-np.arange(320)/55.)
    return (z*(.005/rms(z))).astype('float32')

def make_cases(src,quick=False):
    """Each swap shares the exact same input. No reference from the mix."""
    z=noise()
    for a,b in itertools.combinations(NAMES,2):
        both=mask(src[a]) & mask(src[b])
        if np.sum(both)<0.5*SR:
            raise ValueError('insufficient overlap')
        for d in ([0] if quick else [0,6,-6]):
            u=src[a]*(.05*10**(d/40)/rms(src[a][both]))
            v=src[b]*(.05*10**(-d/40)/rms(src[b][both]))
            mix=u+v+z
            gain=min(1.,.87/np.max(np.abs(mix)))
            mix=np.asarray(mix*gain,np.float32)
            key=f'{a}{b}_{d:+d}'
            yield key,'pair',mix,a,d,u*gain,v*gain,both
            yield key,'pair',mix,b,-d,v*gain,u*gain,both
            if not d and not quick:
                outsider=next(k for k in NAMES if k not in (a,b))
                yield key,'neither',mix,outsider,None,None,None,both
        if quick:
            break
    if not quick:
        for comb in itertools.combinations(NAMES,3):
            all3=np.logical_and.reduce([mask(src[k]) for k in comb])
            if all3.sum()<.25*SR:
                raise ValueError('insufficient three-way overlap')
            mix=sum(src[k] for k in comb)+z
            gain=min(1.,.87/np.max(np.abs(mix)))
            for k in comb:
                yield ''.join(comb),'triple',mix*gain,k,None,src[k]*gain,None,all3
    for a in ('A' if quick else NAMES):
        x=src[a]
        for k in ('AB' if quick else NAMES):
            yield a,'solo' if a==k else 'absent',x,k,None,x if a==k else None,None,mask(x)
        yield 'noise','noise',z,a,None,None,None,np.ones(N,bool)

class Extractor:
    def __init__(self,name,cache,chunk_ms):
        self.name=name
        self.chunk=chunk_ms*16
        self.folder=check(name,cache)
        if name in ('sc10','agent10'):
            if chunk_ms%10 or chunk_ms>80:
                raise ValueError('Scicom requires a multiple of 10 ms up to 80')
            spec=importlib.util.spec_from_file_location('sc_stream_pinned',self.folder/'onnx_stream.py')
            module=importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
            self.make=module.OnnxStream
        elif name=='voxlock':
            if chunk_ms%8:
                raise ValueError('use multiples of 8 ms for VoxLock')
            sys.path.insert(0,str((self.folder/WHEEL).resolve()))
            import voxlock
            if voxlock.__version__!='1.3.1' or WHEEL not in str(voxlock.__file__):
                raise RuntimeError('unexpected VoxLock source')
            self.vl=voxlock.VoxLock(self.folder,precision='int8',threads=1)
            if self.vl.chunk.get_providers() != ['CPUExecutionProvider']:
                raise RuntimeError('Use the CPU-only onnxruntime wheel.')
        else:
            raise ValueError(name)

    def run(self,ref,x):
        if ref.shape!=(SR*3,) or len(x)<SR//10:
            raise ValueError('3 s reference and >= 100 ms input required')
        if self.name in ('sc10','agent10'):
            s=self.make(self.folder,num_threads=1,live_enroll=False,max_frames=self.chunk//160)
            s.set_enrollment(ref)
            if s.live or s.delay!=160:
                raise RuntimeError('unexpected enrollment/delay')
        else:
            s=self.vl.stream(ref)
        chunks=[]; costs=[]; first_emission=None
        cpu0=time.process_time_ns()
        for j in range(0,len(x),self.chunk):
            block=x[j:j+self.chunk]
            before=time.perf_counter_ns()
            out=s.push(block)
            costs.append((time.perf_counter_ns()-before)/1e6)
            if len(out) and first_emission is None:
                first_emission=(j+len(block))/16
            chunks.append(out)
        cpu=(time.process_time_ns()-cpu0)/1e9
        if self.name in ('sc10','agent10'):
            chunks.append(s.push(np.zeros(s.delay+s.hop,np.float32)))
            y=np.concatenate(chunks)[s.delay:s.delay+len(x)]
            s.close()
        else:
            chunks.append(s.flush())
            y=np.concatenate(chunks)
        if y.shape!=x.shape or not np.all(np.isfinite(y)):
            raise RuntimeError('broken stream alignment or non-finite result')
        return y,np.asarray(costs),cpu,first_emission

def evaluate(item,y):
    key,kind,mix,who,sir,clean,other,m=item
    row=dict(case=key,kind=kind,ref=who,sir_db=sir,seconds_scored=m.sum()/SR,
             mixture_sha256=hashlib.sha256(mix.astype('<f4').tobytes()).hexdigest(),
             in_sisdr_db=None,out_sisdr_db=None,delta_db=None,alt_sisdr_db=None,
             target_margin_db=None,clean_delta_rms_db=None,attenuation_db=None,
             silent=bool(rms(y[m])<1e-8),peak=float(np.max(np.abs(y))))
    if clean is None:
        row.update(attenuation_db=db(rms(mix[m]))-db(rms(y[m])))
    else:
        a=sisdr(clean[m],y[m])
        row.update(out_sisdr_db=a,clean_delta_rms_db=db(rms(y[m]))-db(rms(clean[m])))
        if kind in ('pair','triple'):
            orig=sisdr(clean[m],mix[m])
            row.update(in_sisdr_db=orig,delta_db=None if a is None else a-orig)
        if other is not None:
            alt=sisdr(other[m],y[m])
            row.update(alt_sisdr_db=alt,target_margin_db=None if a is None or alt is None else a-alt)
    return row

def stats(arr):
    x=[v for v in arr if v is not None]
    if not len(x): return dict(n=0)
    return dict(n=len(x),min=float(min(x)),median=float(np.median(x)),max=float(max(x)))

def summarize(rows):
    res={}
    for name in ('pair','triple','solo','absent','neither','noise','-6','0','6'):
        group=[r for r in rows if r['kind']==name or str(r['sir_db'])==name]
        if not group: continue
        info={'n':len(group),'silent':sum(int(r['silent']) for r in group)}
        for metric in ('delta_db','out_sisdr_db','target_margin_db','clean_delta_rms_db','attenuation_db'):
            st=stats(r[metric] for r in group)
            if st['n']: info[metric]=st
        if group[0]['kind']=='pair':
            info['target_closer']=sum(int(r['target_margin_db'] is not None and r['target_margin_db']>0) for r in group)
            info['positive_improvement']=sum(int(r['delta_db'] is not None and r['delta_db']>0) for r in group)
        res[name]=info
    return res

def run(args):
    out=args.out
    if out.exists() and any(out.iterdir()):
        raise ValueError('Choose an empty output folder so previous results stay intact.')
    if (args.enroll is None)!=(args.input is None):
        raise ValueError('Use --enroll together with --input')
    if args.enroll and args.input.samefile(args.enroll):
        raise ValueError('Use a separate clean enrollment clip.')
    ms=args.chunk_ms or (10 if args.model in ('sc10','agent10') else 40)
    engine=Extractor(args.model,args.cache,ms)
    out.mkdir(exist_ok=True,parents=True)
    info=dict(model=args.model,chunk_ms=ms,threads=1,python=platform.python_version(),system=platform.system(),
              machine=platform.machine(),onnxruntime=ort.__version__,numpy=np.__version__,samplerate=SR,
              revision=SC_REV if args.model in ('sc10','agent10') else VL_REV,explicit_enrollment=True,
              windows_audio='NOT_MEASURED',network_latency='NOT_MEASURED',game='NOT_MEASURED',
              measurement='offline CPU push loop only; discarded warm-up and enrollment. No pacing, I/O, flush or routing.')
    if args.input:
        ref,x=best3(read16(args.enroll)),read16(args.input)
        if rms(x)<1e-7: raise ValueError('empty input')
        refs={'U':ref}; items=[('own','user',x,'U',None,None,None,None)]
        info['dataset']='private WAVs, metrics unavailable without stems'
    else:
        refs,src=build_sources(check('samples',args.cache))
        items=list(make_cases(src,args.quick))
        info['dataset']='AISHELL-3 '+META['revision']
    first=items[0]
    engine.run(refs[first[3]],first[2][:SR])
    costs=[]; rows=[]; cpu=0.; duration=0.; first_returns=[]
    for i,item in enumerate(items,1):
        key,kind,x,k,*_=item
        y,t,c,first=engine.run(refs[k],x)
        if args.input:
            sf.write(str(out/'processed.wav'),y,SR,subtype='FLOAT')
        else:
            row=evaluate(item,y)
            row['rtf_push']=float(t.sum()/(len(x)/16))
            row['p99_push_ms']=float(np.percentile(t,99))
            rows.append(row)
            with (out/'cases.csv').open('w',encoding='utf-8',newline='') as f:
                writer=csv.DictWriter(f,fieldnames=list(row));writer.writeheader();writer.writerows(rows)
            if kind=='pair' and (key in ('AB_+0','AC_+0') or args.all_audio):
                if not (out/(key+'_mix.wav')).exists():
                    sf.write(str(out/(key+'_mix.wav')),x,SR,subtype='FLOAT')
                sf.write(str(out/(key+'_'+k+'.wav')),y,SR,subtype='FLOAT')
            elif args.all_audio:
                sf.write(str(out/(key+'_'+kind+'_'+k+'.wav')),y,SR,subtype='FLOAT')
        costs.extend(t);cpu+=c;duration+=len(x)/SR;first_returns.append(first)
        print(f'{args.model} {i}/{len(items)} {key} ref={k} pushRTF={t.sum()/(len(x)/16):.3f}',flush=True)
    q=np.asarray(costs)
    info.update(seconds=duration,calls=len(costs),wall_push_rtf=float(q.sum()/(1000*duration)),
        cpu_loop_rtf=cpu/duration,first_nonempty_return_after_input_ms=stats(first_returns),
        **{f'push_p{p}_ms':float(np.percentile(q,p)) for p in (50,95,99,99.9)},
        calls_over_block=int((q>ms).sum()),cases=summarize(rows))
    (out/'summary.json').write_text(json.dumps(info,indent=2,ensure_ascii=False,allow_nan=False),encoding='utf8')
    print('Wrote',out)

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--model',choices=['sc10','agent10','voxlock'],required=True)
    p.add_argument('--cache',type=Path,default=CACHE)
    p.add_argument('--out',type=Path,required=True,help='empty or new directory')
    p.add_argument('--chunk-ms',type=int,choices=range(1,81),metavar='MS')
    p.add_argument('--enroll',type=Path,help='your own mono WAV >=3 s, never uploaded')
    p.add_argument('--input',type=Path,help='mixture to process with --enroll instead of benchmark')
    p.add_argument('--quick',action='store_true',help='A/B, one solo, one absent, noise')
    p.add_argument('--all-audio',action='store_true',help='also save other processed examples')
    run(p.parse_args())
