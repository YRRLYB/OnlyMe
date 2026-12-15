"""Offline paired WASAPI capture audit, no drivers or audio sessions.

For each mono WAV retain its received packet map. All times are integer
100 ns units in the same Windows QPC domain. See the included README.
"""
import argparse, csv, json, tempfile
from pathlib import Path
import numpy as np
import soundfile as sf

COLUMNS=('first_frame','frame_count','sample_qpc_100ns','ready_qpc_100ns','flags')

class Track:
    def __init__(self,wav,log):
        self.x,self.sr=sf.read(str(wav),dtype='float32')
        if self.x.ndim!=1 or self.sr not in (16000,48000) or not np.all(np.isfinite(self.x)):
            raise ValueError('Expected finite mono 16 or 48 kHz WAV')
        with open(log,'r',newline='',encoding='utf-8-sig') as f:
            d=csv.DictReader(f)
            if not set(COLUMNS).issubset(d.fieldnames or ()):raise ValueError('Missing packet columns')
            a=np.array([[int(row[k]) for k in COLUMNS] for row in d],dtype=np.int64)
        if a.ndim!=2 or len(a)<2:raise ValueError('Missing packet rows')
        self.first,self.count,self.q,self.ready,self.flags=a.T
        if self.first[0]!=0 or np.any(self.count<=0) or not np.array_equal(self.first+self.count,np.r_[self.first[1:],len(self.x)]):
            raise ValueError('Packet map must cover each WAV sample exactly once, in order')
        if np.any(np.diff(self.ready)<0) or np.any(self.ready<=0):
            raise ValueError('Impossible QPC receipt times')
        if np.any(self.flags<0) or np.any(self.flags & ~7):
            raise ValueError('Unknown packet flag')
        # WASAPI: 1 = discontinuity, 2 = valid digital silence, 4 = timestamp error.
        self.bad=(self.flags & 5)!=0
        good=~self.bad
        if good.sum()<2 or np.any(self.q[good]<=0) or np.any(np.diff(self.q[good])<=0):
            raise ValueError('Invalid QPC sample times')
        if np.any(self.ready[good]<self.q[good]-10000):
            raise ValueError('Inconsistent QPC timestamps. Use 100 ns units for both clocks.')

    def packet(self,i):
        return int(np.searchsorted(self.first,i,'right')-1)

    def stamps(self,i):
        j=self.packet(i)
        return int(self.ready[j]), int(self.q[j])+round((i-int(self.first[j]))*1e7/self.sr)

    def invalid(self,lo,hi):
        return bool(self.bad[self.packet(lo):self.packet(hi-1)+1].any())

def correlate(x,y,sr):
    """Zero-mean normalized sliding correlation; reject ambiguous repeated tones."""
    x=x.astype('float64');y=y.astype('float64')
    n=len(x);x-=np.mean(x)
    nfft=1 << (n+len(y)-2).bit_length()
    conv=np.fft.irfft(np.fft.rfft(x[::-1],nfft)*np.fft.rfft(y,nfft),nfft)[n-1:len(y)]
    s=np.r_[0.,np.cumsum(y)]
    ss=np.r_[0.,np.cumsum(y*y)]
    energy=np.maximum(0,(ss[n:]-ss[:-n])-(s[n:]-s[:-n])**2/n)
    corr=np.abs(conv)/np.sqrt(np.maximum(1e-15,energy*np.sum(x*x)))
    i=int(np.argmax(corr)); top=float(corr[i])
    gap=max(2,round(sr*.002))
    corr[max(0,i-gap):i+gap+1]=0
    return i,top,float(np.max(corr))

def summary(v):
    if not v:return None
    return {f'p{p}':round(float(np.percentile(v,p)),4) for p in (50,95,99,99.9,100)}

def audit(raw,wet,search_ms=500,hop_ms=200):
    if raw.sr!=wet.sr:raise ValueError('Use the same sample rate on both diagnostic readers.')
    if not (40<=search_ms<=3000 and 20<=hop_ms<=2000):raise ValueError('Bad search/hop range')
    if min(raw.ready[-1],wet.ready[-1])<=max(raw.ready[0],wet.ready[0]):
        raise ValueError('No overlap in QPC time')
    sr=raw.sr
    width=round(.12*sr)
    half=width//2
    report=[]
    for start in range(0,len(raw.x)-width+1,round(sr*hop_ms/1000)):
        x=raw.x[start:start+width]
        if float(np.std(x))<10**(-48/20):continue
        c=start+half
        r0,q0=raw.stamps(c)
        rec={'raw_frame':c,'reason':'unmatched'}
        report.append(rec)
        if raw.invalid(start,start+width):
            rec['reason']='raw_timestamp_or_gap'
            continue
        # Search around actual receipt times so the two recorders may start at different moments.
        i0=int(np.searchsorted(wet.ready,r0-400000,'left'))
        i1=int(np.searchsorted(wet.ready,r0+search_ms*10000,'right'))
        if i0>=len(wet.first) or i1==0 or i1<=i0:continue
        lo=max(0,int(wet.first[i0])-half)
        hi=min(len(wet.x),int(wet.first[i1-1]+wet.count[i1-1])+half)
        if hi-lo<width:continue
        shift,peak,next_peak=correlate(x,wet.x[lo:hi],sr)
        rec.update(peak=round(peak,5),next_peak=round(next_peak,5))
        j=lo+shift
        if peak<.35 or next_peak>=.9*peak:
            rec['reason']='weak_or_ambiguous'
            continue
        if wet.invalid(j,j+width):
            rec['reason']='wet_timestamp_or_gap'
            continue
        r1,q1=wet.stamps(j+half)
        lag=(r1-r0)/10000.
        rec.update(wet_frame=j+half,ready_ms=lag,sample_ms=(q1-q0)/10000.,
                   reason='ok' if -40<=lag<=search_ms else 'out_of_range')
    good=[r for r in report if r['reason']=='ok']
    lags=[r['ready_ms'] for r in good]
    eps=summary(lags)
    coverage=len(good)/max(len(report),1)
    discontinuities=int(np.sum((raw.flags&1)>0)+np.sum((wet.flags&1)>0))
    bad_stamps=int(np.sum((raw.flags&4)>0)+np.sum((wet.flags&4)>0))
    alerts=[]
    if len(good)<200:alerts.append('fewer_than_200_matched_windows')
    if coverage<.95:alerts.append('less_than_95_percent_matched')
    if discontinuities or bad_stamps:alerts.append('gap_or_timestamp_error')
    if lags and min(lags)<-3:alerts.append('check_negative_lag_and_clock_mapping')
    if eps and eps['p100']>search_ms-20:alerts.append('increase_search_range')
    status='INCONCLUSIVE' if alerts else ('WITHIN_DELAY_BUDGET' if
         eps['p50']<=25 and eps['p95']<=35 and eps['p99']<=45 else 'OVER_DELAY_BUDGET')
    return {'scope':'reader-to-reader extra delay, no game codec or network',
            'status':status,'alerts':alerts,'active_windows':len(report),'matched_windows':len(good),
            'coverage':coverage,'ready_ms':eps,'sample_ms':summary([r['sample_ms'] for r in good]),
            'discontinuity_packets':discontinuities,'timestamp_error_packets':bad_stamps,
            'search_ms':search_ms,'hop_ms':hop_ms,'window_ms':120,'sample_rate':sr},report

def selftest():
    """A digital delay and common QPC are simulated. Nothing here is a Windows measurement."""
    rng=np.random.default_rng(14600)
    with tempfile.TemporaryDirectory() as wd:
        root=Path(wd)
        def fake(name,w,sr,packet,offset_ms=0,bad=-1):
            qw=root/(name+'.wav'); qc=root/(name+'.csv')
            sf.write(str(qw),w,sr,subtype='FLOAT')
            t=2222000000000+offset_ms*10000
            with qc.open('w',encoding='utf8',newline='') as f:
                writer=csv.writer(f);writer.writerow(COLUMNS)
                for j,i in enumerate(range(0,len(w),packet)):
                    n=min(packet,len(w)-i)
                    writer.writerow((i,n,t+round(i*1e7/sr),t+round((i+n)*1e7/sr),4 if j==bad else 0))
            return Track(qw,qc)
        for sr in (16000,48000):
            p=sr//200
            x=(.08*rng.standard_normal(sr*6)).astype('float32')
            a=fake('a',x,sr,p)
            # Device B starts 75 ms before A. The physical extra delay is 30 ms.
            y=np.r_[np.zeros(21*p),x*.7,np.zeros(p*2)]
            b=fake('b',y,sr,p,offset_ms=-75)
            q,_=audit(a,b,180)
            if q['coverage']<.99 or q['ready_ms']['p50']!=30 or q['sample_ms']['p95']!=30 or q['status']!='INCONCLUSIVE':
                raise ValueError(q)
            if audit(a,fake('c',np.zeros_like(x),sr,p),180)[0]['matched_windows']:
                raise ValueError('Silence must never match')
            if audit(a,fake('d',y,sr,p,-75,80),180)[0]['timestamp_error_packets']!=1:
                raise ValueError('Timestamp error not reported')
        # Also exercise both outcomes with at least 200 scored windows.
        a=fake('long',np.tile(x,8),sr,p)
        for lag,expected in [(25,'WITHIN_DELAY_BUDGET'),(30,'OVER_DELAY_BUDGET'),(80,'OVER_DELAY_BUDGET')]:
            b=fake('test',np.r_[np.zeros((lag//5)*p),a.x*.65],sr,p)
            q,_=audit(a,b,140)
            if q['status']!=expected or q['ready_ms']['p50']!=lag:raise ValueError(q)
        print('PASS: synthetic 16/48 kHz, offset launches, 25/30/80 ms, mute, timestamp fault, coverage and budgets.')

if __name__=='__main__':
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--self-test',action='store_true')
    ap.add_argument('--raw',nargs=2,metavar=('WAV','CSV'))
    ap.add_argument('--virtual',nargs=2,metavar=('WAV','CSV'))
    ap.add_argument('--out',type=Path)
    ap.add_argument('--search-ms',type=int,default=500)
    ap.add_argument('--hop-ms',type=int,default=200)
    a=ap.parse_args()
    if a.self_test:
        selftest()
    else:
        if not (a.raw and a.virtual and a.out):ap.error('provide --raw WAV CSV --virtual WAV CSV --out NEW_FOLDER')
        if a.out.exists() and any(a.out.iterdir()):ap.error('Choose an empty output folder')
        stats,windows=audit(Track(*a.raw),Track(*a.virtual),a.search_ms,a.hop_ms)
        a.out.mkdir(exist_ok=True,parents=True)
        result=json.dumps(stats,indent=2,allow_nan=False)
        (a.out/'latency.json').write_text(result,encoding='utf8')
        with (a.out/'matches.csv').open('w',newline='',encoding='utf8') as f:
            w=csv.DictWriter(f,fieldnames=['raw_frame','wet_frame','reason','peak','next_peak','ready_ms','sample_ms'])
            w.writeheader();w.writerows(windows)
        print(result)
