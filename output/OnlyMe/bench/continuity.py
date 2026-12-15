"""One 40 s stream per configuration. Fixed A, no resets between the five blocks.
Each stream repeats the same interferer and noise in all blocks. No I/O devices.
"""
from pathlib import Path
import argparse, hashlib, json
from experiment import (Extractor, check, build_sources, make_cases, SR, N, np,
                        rms, db, sisdr, mask, CACHE)

def run(cache, output, models, case):
    if output.exists():
        raise FileExistsError(f'Select a new file: {output}')
    refs, src = build_sources(check('samples', cache))
    pair = next(i for i in make_cases(src) if i[0]==case and i[3]=='A')
    key, _, mixture, ref, _, target, other, overlap = pair
    # Keep the interferer and fixed noise at the original mixture levels.
    bed = np.asarray(mixture-target, dtype=np.float32)
    active_b = mask(other)
    signal = np.concatenate([bed, mixture, bed, mixture, bed])
    assert len(signal)==5*N and np.isfinite(signal).all()
    meta = dict(source=key, fixed=ref, sr=SR, duration_s=len(signal)/SR,
                reset_between_sections=False, live_enrollment=False,
                float32le_sha256=hashlib.sha256(signal.astype('<f4').tobytes()).hexdigest(),
                scope='offline replay. One repeated speaker pair. No device or time measurements.',
                results={})
    for name in dict.fromkeys(models):
        ms = 40 if name=='voxlock' else 10
        engine = Extractor(name, cache, ms)
        y, _, _, _ = engine.run(refs[ref], signal)
        track = []
        for i, part in enumerate(np.split(y, 5)):
            m = overlap if i%2 else active_b
            silent = rms(part[m]) < 1e-8
            row = dict(start_s=i*N/SR, end_s=(i+1)*N/SR, kind='pair' if i%2 else 'absent',
                       scored_s=float(m.sum()/SR), silent=bool(silent))
            if i%2:
                a,b = sisdr(target[m],part[m]), sisdr(other[m],part[m])
                row['delta_db'] = None if a is None else a-sisdr(target[m],mixture[m])
                row['target_margin_db'] = None if a is None or b is None else a-b
                row['clean_level_change_db'] = None if silent else db(rms(part[m]))-db(rms(target[m]))
            else:
                row['attenuation_db'] = None if silent else db(rms(bed[m]))-db(rms(part[m]))
            track.append(row)
        meta['results'][name]=dict(chunk_ms=ms, sections=track)
        print(name, [(r['kind'],r.get('attenuation_db', r.get('delta_db'))) for r in track],flush=True)
    output.parent.mkdir(parents=True,exist_ok=True)
    with output.open('x', encoding='utf-8') as stream:
        json.dump(meta,stream,ensure_ascii=False,allow_nan=False,indent=2)

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cache',type=Path,default=CACHE)
    parser.add_argument('--out',type=Path,required=True)
    parser.add_argument('--models',nargs='+',choices=['sc10','agent10','voxlock'],
                        default=['sc10','agent10','voxlock'])
    parser.add_argument('--case', choices=['AB_+6','AC_+0'], default='AB_+6')
    args=parser.parse_args()
    run(args.cache,args.out,args.models,args.case)
