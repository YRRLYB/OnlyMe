"""Evidence length vs speaker discrimination. Clean-speech probe only.
Runs offline. No microphone is opened. No similarity threshold is fitted.
"""
import argparse, csv, json, time
from pathlib import Path
from experiment import check, SR, N, NAMES, np, ort, CACHE, best3, rms, build_sources, Extractor
import kaldi_native_fbank as knf

def normalize(e):
    n = np.linalg.norm(e)
    if not np.isfinite(n) or n<1e-8:
        raise ValueError('invalid speaker embedding')
    return e/n

class ChineseSpeakerEncoder:
    def __init__(self,cache):
        so=ort.SessionOptions()
        so.intra_op_num_threads=1
        so.inter_op_num_threads=1
        so.execution_mode=ort.ExecutionMode.ORT_SEQUENTIAL
        self.model=ort.InferenceSession(str(check('camp',cache)/'campplus.onnx'),so,providers=['CPUExecutionProvider'])
        opts=knf.FbankOptions()
        opts.mel_opts.num_bins=80
        opts.frame_opts.samp_freq=16000
        opts.frame_opts.snip_edges=True
        opts.frame_opts.dither=0
        self.opts=opts

    def __call__(self,x):
        f=knf.OnlineFbank(self.opts)
        f.accept_waveform(SR,x.tolist())
        f.input_finished()
        feats=np.stack([f.get_frame(i) for i in range(f.num_frames_ready)]).astype('float32')
        feats-=feats.mean(0,keepdims=True)
        return normalize(self.model.run(['embedding'],{'x':feats[None]})[0][0])

def auc(true,other):
    d=np.asarray(true)[:,None]-np.asarray(other)[None,:]
    return float(np.mean((d>0)+0.5*(d==0)))

def run(cache,out):
    refs,src=build_sources(check('samples',cache))
    enc=Extractor('sc10',cache,10)
    stream=enc.make(enc.folder,num_threads=1,live_enroll=False)
    encoders={'sc10':lambda x:normalize(stream.embed(x)[0]),'camp':ChineseSpeakerEncoder(cache)}
    out.mkdir(exist_ok=True,parents=True)
    if any(out.iterdir()):raise ValueError('Choose a fresh output folder')
    rows=[]; stats=[]
    for name,embed in encoders.items():
        E=np.stack([embed(refs[k]) for k in NAMES])
        for length in (160,320,480,640,960,1600):
            samples=16*length
            times=[]; true=[]; other=[]
            for i,k in enumerate(NAMES):
                for end in range(samples,N+1,16*240):
                    x=src[k][end-samples:end]
                    if rms(x)<.01: continue
                    t=time.perf_counter_ns()
                    z=embed(x)
                    times.append((time.perf_counter_ns()-t)/1e6)
                    v=E@z
                    true.append(float(v[i]))
                    other.extend(np.delete(v,i).tolist())
                    rows.append(dict(encoder=name,window_ms=length,end_ms=end//16,speaker=k,
                                **{j:float(w) for j,w in zip(NAMES,v)}))
            stats.append(dict(encoder=name,window_ms=length,n_pos=len(true),n_neg=len(other),
                        auc=auc(true,other),true_median=float(np.median(true)),
                        other_median=float(np.median(other)),p50_ms=float(np.median(times)),p95_ms=float(np.percentile(times,95))))
            print(name,length,'ms  AUC %.4f  P50 %.2f ms'%(stats[-1]['auc'],stats[-1]['p50_ms']),flush=True)
    with (out/'windows.csv').open('w',encoding='utf8',newline='') as f:
        w=csv.DictWriter(f,fieldnames=list(rows[0]));w.writeheader();w.writerows(rows)
    (out/'probe.json').write_text(json.dumps(stats,indent=2,allow_nan=False),encoding='utf8')

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--cache',type=Path,default=CACHE)
    p.add_argument('--out',type=Path,required=True)
    args=p.parse_args()
    run(args.cache,args.out)
