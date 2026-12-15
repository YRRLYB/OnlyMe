"""Self-tests for the fixed-enrollment benchmark. No network, model or microphone."""
import argparse, collections, csv, math
from pathlib import Path
from experiment import np, mask, sisdr, rms, db, best3, SR, N, META, CACHE, check, build_sources, make_cases, evaluate

def insist(ok,msg):
    if not ok:
        raise RuntimeError(msg)

def sanity():
    rng=np.random.default_rng(11)
    s=rng.normal(size=N).astype('float32')*.03
    b=rng.normal(size=N).astype('float32')*.03
    x=s+b
    m=mask(x)
    item=('AB_+0','pair',x,'A',0,s,b,m)
    insist(abs(sisdr(s,x))<.1, 'equal power expected')
    insist(sisdr(s,np.zeros_like(s)) is None, 'silent must not get SI-SDR credit')
    insist(abs(evaluate(item,x)['delta_db'])<1e-8,'passthrough')
    insist(evaluate(item,s)['target_margin_db']>80,'correct oracle')
    insist(evaluate(item,b)['target_margin_db']< -80,'swap detection')
    insist(evaluate(item,np.zeros_like(x))['delta_db'] is None,'mute detection')
    missing=('B','absent',b,'A',None,None,None,m)
    insist(abs(evaluate(missing,b*0.1)['attenuation_db']-20)<1e-4,'absence dB')
    insist(len(best3(x))==SR*3,'reference')
    for value in [np.zeros(4*SR),np.ones(2*SR)]:
        try: best3(value)
        except ValueError: continue
        raise RuntimeError('invalid enrollment')
    enroll={f for spec in META['speakers'].values() for f in spec['enroll']}
    tests={f for spec in META['speakers'].values() for f in spec['test']}
    insist(not enroll.intersection(tests) and len(tests|enroll)==24,'split')
    print('PASS: metric invariants, counterexamples, clean-reference split.')

def check_inputs(cache):
    refs,src=build_sources(check('samples',cache))
    cases=list(make_cases(src))
    insist(len(cases)==74,'case count')
    pairs=collections.defaultdict(list)
    for case in cases:
        key,kind,mix,k,sir,clean,other,both=case
        insist(np.abs(mix).max()<1 and np.all(np.isfinite(mix)),'invalid mixture')
        if kind=='pair':
            pairs[key].append(case)
            insist(abs(db(rms(clean[both])/rms(other[both]))-sir)<1e-4,'bad level')
    insist(len(pairs)==18,'pair count')
    for p in pairs.values():
        insist(len(p)==2 and p[0][3]!=p[1][3] and np.array_equal(p[0][2],p[1][2]),'bad swap')
    print('PASS: 74 cases, no input overload, all SIR values, same signal in all 18 swaps.')

def check_csv(path):
    with path.open(newline='',encoding='utf8') as f: rows=list(csv.DictReader(f))
    insist(collections.Counter(r['kind'] for r in rows)==dict(pair=36,triple=12,solo=4,absent=12,neither=6,noise=4),'incomplete results')
    by=collections.defaultdict(list)
    for r in rows:
        if r['kind']=='pair': by[r['case']].append(r)
        for k in ('rtf_push','p99_push_ms','peak','seconds_scored'):
            insist(math.isfinite(float(r[k])),f'bad {k}')
    insist(len(by)==18,'number of fixed mixtures')
    for key,g in by.items():
        insist(len(g)==2 and set(t['ref'] for t in g)==set(key[:2]) and len(set(t['mixture_sha256'] for t in g))==1,'mixture mismatch')
    for label,parts in [('equal',[g for g in by.values() if g[0]['sir_db']=='0']),('all',list(by.values()))]:
        wins=sum(all(t['target_margin_db'] and float(t['target_margin_db'])>0 for t in g) for g in parts)
        print(path,label,'both outputs closer to their own targets:',wins,'/',len(parts))
    return {(r['case'],r['kind'],r['ref']):r['mixture_sha256'] for r in rows}

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--samples',action='store_true')
    p.add_argument('--cache',type=Path,default=CACHE)
    p.add_argument('results',nargs='*',type=Path)
    a=p.parse_args()
    sanity()
    if a.samples: check_inputs(a.cache)
    seen=None
    for path in a.results:
        new=check_csv(path)
        if seen is not None: insist(new==seen,'models used different inputs')
        seen=new
