# SPDX-License-Identifier: Apache-2.0
"""Independent NumPy MIMO reference adapted from Aerial-Vortex c9b4dad."""

from functools import lru_cache
from pathlib import Path

import numpy as np


@lru_cache(maxsize=2)
def wfreq_tables(width):
    tones = width * 6
    weight_count = 3 * tones * (tones + 1)
    shift_end = weight_count + 2 * tones
    path = Path(__file__).with_name("coefficients") / f"wfreq{width}.bin"
    values = np.fromfile(path, dtype="<f4")
    if values.size != shift_end + 2 * (2 * tones + 1):
        raise ValueError(f"Invalid WFreq table size in {path}")
    weights = values[:weight_count].reshape(3, tones, tones + 1)
    shift = values[weight_count:shift_end].view("<c8")
    unshift = values[shift_end:].view("<c8")
    return weights, shift, unshift


def pack(bits):
    a=np.asarray(bits,np.uint8).reshape(-1);return np.packbits(np.pad(a,(0,(-len(a))%32)),bitorder='little').view('<u4')


def qam(q):
    def gray(k):
        m=1
        for j in range(q//2-1,0,-1):m=(1<<(q//2-j))-(1-2*((k>>j)&1))*m
        return (1-2*(k&1))*m/np.sqrt(2*(2**q-1)/3)
    return np.array([gray(j) for j in range(1<<(q//2))],np.float32)


def gold(c,n):
    # Independent direct recurrence, no device LUT or CUDA.
    a=np.zeros(1600+n+31,np.uint8);b=np.zeros_like(a);a[0]=1;b[:31]=[(c>>j)&1 for j in range(31)]
    for t in range(1600+n):a[t+31]=a[t+3]^a[t];b[t+31]=b[t+3]^b[t+2]^b[t+1]^b[t]
    return a[1600:1600+n]^b[1600:1600+n]


def pilot_seq(f):
    ci=(1<<17)*3*(2*41+1)+2*41;v=1-2*gold(ci&0x7fffffff,f).reshape(-1,2).astype(np.float32)
    return ((v[:,0]+1j*v[:,1])/np.sqrt(2)).astype(np.complex64)


def complex_noise(rng,shape,cov):
    v=(rng.standard_normal(shape)+1j*rng.standard_normal(shape))/np.sqrt(2);return (v@np.linalg.cholesky(cov).T).astype(np.complex64)


def fixture(rb,l,r,q,snr,selective,seed,rank_deficient=False,diag=False):
    rng=np.random.default_rng(seed);f=12*rb;d=11
    def mat(shape):return (rng.standard_normal(shape)+1j*rng.standard_normal(shape))/np.sqrt(2)
    a,_=np.linalg.qr(mat((r,l)));mix=np.eye(l)+.22*mat((l,l))/np.sqrt(l);h0=a@mix
    if rank_deficient:h0[:,1]=h0[:,0]*.999
    h=np.repeat(h0[None],f,axis=0)
    if selective:h+=.09*mat((r,l))[None]/np.sqrt(r)*np.exp(-2j*np.pi*np.arange(f)[:,None,None]/2048)
    ii=np.arange(r);delta=ii[:,None]-ii[None,:];cov=10**(-snr/10)*(.35**np.abs(delta))*np.exp(1j*.51*delta)
    if diag:cov=np.diag(np.diag(cov).real)
    noise=complex_noise(rng,(d+1,f,r),cov);obs=complex_noise(rng,(512,r),cov) if l>2 else None
    bits=rng.integers(0,2,d*f*l*q,dtype=np.uint8)
    return dict(bits=bits,pilot=pilot_seq(f),h=h.astype(np.complex64),noise=noise,noise_obs=obs,q=q,data_symbols=d,diag=diag)


def reference(case,bits):
    h=case['h'].astype(np.complex128);f,r,l=h.shape;q=case['q'];d=case['data_symbols'];seq=case['pilot'].astype(np.complex128)
    # Construct the standard layer grid independently.
    p=np.zeros((f,l),np.complex128);beta=float(case.get('pilot_beta',np.sqrt(2) if case.get('estimator')=='wfreq' else 1.))
    for port in range(l):
        p[port//2::2,port]=beta*seq*((-1.)**(np.arange(f//2)*(port%2)))
    amp=qam(q).astype(np.float64);b=bits.reshape(d,f,l,q);u=(b[...,::2]*(1<<np.arange(q//2))).sum(-1);v=(b[...,1::2]*(1<<np.arange(q//2))).sum(-1)
    x=np.concatenate((p[None],amp[u]+1j*amp[v]),axis=0)
    y=np.einsum('krl,skl->skr',h,x)+case['noise']
    # Solve each pilot group's full four-tone LS problem, independent of the kernel's pair formulas.
    ls=np.stack([np.linalg.lstsq(p[k:k+4],y[0,k:k+4],rcond=None)[0].T for k in range(0,f,4)])
    est=np.empty((f,r,l),np.complex128);axis=np.arange(f)
    if case.get('estimator')=='wfreq':
        rb=f//12;fi=8 if rb>=8 and rb%4==0 else 4;ni=fi*6;fo=fi//2;w,sh,un=wfreq_tables(fi);w=w.astype(np.float64);sh=sh.astype(np.complex128);un=un.astype(np.complex128)
        count=(rb+fo-1)//fo
        for block in range(count):
            lo=block*ni;hi=min(lo+ni,f);start=0 if block==0 else rb-fi if block==count-1 else block*fo-fo//2
            filt=1 if block==0 else 2 if block==count-1 else 0;offs=0 if block==0 else ni if block==count-1 else ni//2
            tones=np.arange(start*6,start*6+ni);cols=np.arange(hi-lo)+(12 if fi==4 and rb%2 and block==count-1 else 0)
            for port in range(l):
                grid=port//2;j=cols+1-grid;occ=(-1.)**(np.arange(ni)*(port%2))
                inp=y[0,2*tones+grid]*((seq[tones].conj()*sh*occ)[:,None]);mat=w[filt][:,j].T
                est[lo:hi,:,port]=(mat@inp)*un[offs+j,None]*(np.sqrt(2)/beta)
    else:
        for i in range(r):
            for k in range(l):
                centers=4*np.arange(f//4)+1+k//2;z=ls[:,i,k];est[:,i,k]=np.interp(axis,centers,z.real)+1j*np.interp(axis,centers,z.imag)
    if case['noise_obs'] is None and l>2:
        pred=np.empty((f,r),np.complex128);weights=np.empty(f,np.float64)
        for jj in range(f//4):
            indices=[z for z in (jj-1,jj+1) if 0<=z<f//4];avg=ls[indices].mean(0)
            pred[4*jj:4*jj+4]=p[4*jj:4*jj+4]@avg.T
            for t in range(4):weights[4*jj+t]=1/(1+min(2,l-2*(t%2))/(2*len(indices)))
        obs=(y[0]-pred)*np.sqrt(weights[:,None])
    else:obs=case['noise_obs'] if case['noise_obs'] is not None else y[0,1::2]
    obs=obs.astype(np.complex128);cov=obs.T@obs.conj()/len(obs);diag=np.diag(np.diag(cov));cov=diag+(cov-diag)*(0 if case['diag'] else .98)+np.eye(r)*1e-5
    Ri=np.linalg.inv(cov);B=est.conj().transpose(0,2,1)@Ri;E=np.linalg.inv(np.eye(l)+B@est)
    ree=np.maximum(np.diagonal(E,axis1=1,axis2=2).real,1e-7);gain=np.maximum(1-ree,0);lam=np.minimum(10,1/np.maximum(1-ree,1e-30));precision=np.minimum(10000,1/(lam*ree));w=(E@B)*lam[:,:,None]
    z=np.einsum('klr,skr->skl',w,y[1:]);llr=np.empty((d,f,l,q),np.float64)
    # Vectorized full axis constellation distances and independent minima.
    for a,coord in enumerate((z.real,z.imag)):
        dist=(coord[...,None]-amp)**2
        for k in range(q//2):
            mask=((np.arange(len(amp))>>k)&1).astype(bool);llr[...,2*k+a]=(dist[...,mask].min(-1)-dist[...,~mask].min(-1))*precision[None]
    return dict(tx=x,rx=y,ls=ls,est=est,cov=cov,ri=Ri,w=w,gain=gain,precision=precision,E=E,sym=z,llr=llr)
