"""Counterfactual, offline, trailing verification on a fixed TSE output.
Tests two initialization choices, not a recommended production gate.
"""
import argparse, csv, json
from pathlib import Path
from experiment import SR, N, NAMES, HOP, META, CACHE, check, build_sources, make_cases
from experiment import np, rms, db, read16, evaluate, stats
from probe import ChineseSpeakerEncoder

WIN=640*16
STRIDE=160*16
FINISH=40*16                      # fixed assumed asynchronous delay, not a measured real-time guarantee
FADE=5*16
THRESHOLD=.30                     # predeclared illustrative value, not learned from test cases

def decisions(encoder,reference,pre):
    events=[]
    for end in range(WIN,len(pre)-FINISH,STRIDE):
        x=pre[end-WIN:end]
        if rms(x)<.0032:
            events.append((end+FINISH,None))
        else:
            events.append((end+FINISH,float(encoder(x) @ reference)))
    return events

def apply(pre,events,policy):
    # A decision never rewrites past samples. Verify un-gated output to allow re-opening.
    if policy=='original':return pre.copy()
    state=(policy=='open')
    env=np.full(len(pre),float(state),dtype='float32')
    for p,sim in events:
        if sim is None:continue
        new=sim>=THRESHOLD
        if new==state:continue
        env[p:p+FADE]=np.linspace(float(state),float(new),FADE,endpoint=False)
        env[p+FADE:]=float(new)
        state=new
    return pre*env

def first_activity(v):
    y=v.reshape(-1,HOP).astype('float64')
    level=np.sqrt(np.mean(y*y,axis=1))
    i=np.flatnonzero(level>level.max()*.05)
    return int(i[0]*HOP) if len(i) else None

def run(cache,indir,out):
    if out.exists() and any(out.iterdir()):raise ValueError('Use a new output folder')
    refs,src=build_sources(check('samples',cache))
    encoder=ChineseSpeakerEncoder(cache)
    templates={k:encoder(a) for k,a in refs.items()}
    model=json.loads((indir/'summary.json').read_text(encoding='utf8'))
    if (model['model'],model['chunk_ms'])!=('sc10',10):raise ValueError('Run sc10 10 ms --all-audio first')
    out.mkdir(parents=True,exist_ok=True)
    rows=[]; score=[]
    for item in make_cases(src):
        key,kind,mix,k,sir,clean,other,m=item
        if kind not in ('solo','absent','neither','pair') or sir not in (None,0):continue
        path=key+('_' if kind=='pair' else '_'+kind+'_')+k+'.wav'
        pre=read16(indir/path)
        if len(pre)!=N:raise ValueError('Length mismatch')
        events=decisions(encoder,templates[k],pre)
        score.extend(dict(case=key,kind=kind,ref=k,available_ms=p//16,similarity=sim) for p,sim in events)
        for policy in ('original','open','closed'):
            y=apply(pre,events,policy)
            row=evaluate(item,y)
            row.update(policy=policy,prefix_delta_db=None,first_300_loss_db=None,drop_10db=None)
            # Prefix: 300 ms starting at the first active 20 ms frame in the single-speaker *input*.
            if kind in ('solo','absent'):
                start=first_activity(mix)
                rng=slice(start,start+4800)
                level=db(rms(y[rng]))-db(rms(mix[rng]))
                row.update(prefix_delta_db=level,first_300_loss_db=-level,drop_10db=bool(level < -10.))
            row.update(n_checks=sum(int(sim is not None) for _,sim in events))
            rows.append(row)
            if kind=='solo' and k=='A':
                import soundfile as sf
                sf.write(str(out/('solo_A_'+policy+'.wav')),y,SR,subtype='FLOAT')
        print('guard',key,kind,k,flush=True)
    for name,data in [('guard-cases.csv',rows),('guard-scores.csv',score)]:
        with (out/name).open('w',encoding='utf8',newline='') as f:
            w=csv.DictWriter(f,fieldnames=list(data[0]));w.writeheader();w.writerows(data)
    report=dict(trailing_window_ms=640,hop_ms=160,simulated_compute_ms=40,threshold=THRESHOLD,
                note='Offline post-test. No future access. Each 8 s case gets a fresh state. Silence used only for an explicit gate, not SI-SDR credit.')
    for policy in ('original','open','closed'):
        chosen=[r for r in rows if r['policy']==policy]
        def group(k):return [r for r in chosen if r['kind']==k]
        report[policy]=dict(
            n=len(chosen),absent_reduction=stats(r['attenuation_db'] for r in group('absent')),
            neither_reduction=stats(r['attenuation_db'] for r in group('neither')),
            solo_prefix_drops_10db=sum(r['drop_10db'] for r in group('solo')),
            absent_prefix_leak_within_10db=sum(not r['drop_10db'] for r in group('absent')),
            solo_output_sisdr=stats(r['out_sisdr_db'] for r in group('solo')),
            equal_pair_improvement=stats(r['delta_db'] for r in group('pair')),
            equal_pair_silent=sum(r['silent'] for r in group('pair')),
            equal_pair_level_delta=stats(r['clean_delta_rms_db'] for r in group('pair')))
    (out/'guard.json').write_text(json.dumps(report,indent=2,allow_nan=False),encoding='utf8')

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--cache',type=Path,default=CACHE)
    p.add_argument('--sc10',type=Path,required=True)
    p.add_argument('--out',type=Path,required=True)
    a=p.parse_args()
    run(a.cache,a.sc10,a.out)
