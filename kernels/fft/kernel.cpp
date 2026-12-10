/* SPDX-License-Identifier: Apache-2.0
 * Floating-point stages 3–12 from Aerial-Vortex (see NOTICE.md).
 * Retains the original floating-point operation order.
 */
#include <vx_spawn2.h>
#include "args.h"
struct IQ{float r,i;};
static inline IQ add(IQ a,IQ b){return{a.r+b.r,a.i+b.i};}
static inline IQ sub(IQ a,IQ b){return{a.r-b.r,a.i-b.i};}
static inline IQ mul(IQ a,IQ w,bool inv){if(inv)w.i=-w.i;return{a.r*w.r-a.i*w.i,a.r*w.i+a.i*w.r};}
static inline IQ times(IQ a,float x){return{a.r*x,a.i*x};}
template<unsigned WIDTH>static inline void flocal(IQ* x,const IQ* tw,unsigned n,unsigned len,bool inv){
    constexpr unsigned half=WIDTH/2;
    for(unsigned k=threadIdx.x;k<len/2;k+=blockDim.x){unsigned j=k%half,a=(k/half)*WIDTH+j;IQ u=x[a],b=mul(x[a+half],tw[j*(n/WIDTH)],inv);x[a]=add(u,b);x[a+half]=sub(u,b);}
    __syncthreads();
}

__kernel void kernel_main(FftArg* __UNIFORM__ a){auto p=a->p;auto v=a->v;unsigned tid=threadIdx.x,nt=blockDim.x,i=blockIdx.x*nt+tid;
#if STAGE==3
    // Floating complex FFT: tile-local work, then one kernel per global pass.
    unsigned n=v[0],len=n<256?n:256,tiles=n/len,b=blockIdx.x/tiles,base=(blockIdx.x%tiles)*len;bool inv=v[2];auto in=reinterpret_cast<const IQ*>(p[0]);auto tw=reinterpret_cast<const IQ*>(p[1]);auto rev=reinterpret_cast<const uint32_t*>(p[2]);auto out=reinterpret_cast<IQ*>(p[3]);auto x=reinterpret_cast<IQ*>(__local_mem());
    for(unsigned j=tid;j<len;j+=nt)x[j]=in[b*n+rev[base+j]];__syncthreads();
    flocal<2>(x,tw,n,len,inv);flocal<4>(x,tw,n,len,inv);flocal<8>(x,tw,n,len,inv);flocal<16>(x,tw,n,len,inv);flocal<32>(x,tw,n,len,inv);flocal<64>(x,tw,n,len,inv);flocal<128>(x,tw,n,len,inv);if(len>=256)flocal<256>(x,tw,n,len,inv);
    for(unsigned j=tid;j<len;j+=nt)out[b*n+base+j]=x[j];
#elif STAGE==4
    unsigned n=v[0],width=v[3],half=width/2;if(i>=v[1]*(n/2))return;unsigned j=(i%(n/2))%half,k=(i%(n/2))/half*width+j;auto x=reinterpret_cast<IQ*>(p[0])+(i/(n/2))*n;auto tw=reinterpret_cast<const IQ*>(p[1]);IQ u=x[k],b=mul(x[k+half],tw[j*(n/width)],v[2]);x[k]=add(u,b);x[k+half]=sub(u,b);
#elif STAGE==5
    if(i>=v[0]*v[1])return;auto x=reinterpret_cast<const IQ*>(p[0]);auto out=reinterpret_cast<IQ*>(p[1]);out[i]=times(x[i],a->f[0]);
#elif STAGE==6
    // Active centered frequency grid -> full FFT order with zero guard bands.
    unsigned n=v[0],f=v[2],lo=v[3];if(i>=v[1]*n)return;unsigned b=i/n,j=i%n,centered=(j+n/2)%n;auto in=reinterpret_cast<const IQ*>(p[0]);auto out=reinterpret_cast<IQ*>(p[1]);out[i]=(centered>=lo&&centered<lo+f)?in[b*f+centered-lo]:IQ{0,0};
#elif STAGE==7
    // Insert cyclic prefix using per-symbol CP length and offsets.
    unsigned n=v[0],b=blockIdx.x;auto in=reinterpret_cast<const IQ*>(p[0])+b*n;auto cp=reinterpret_cast<const uint32_t*>(p[1]);auto off=reinterpret_cast<const uint32_t*>(p[2]);auto out=reinterpret_cast<IQ*>(p[3])+off[b];unsigned c=cp[b];
    for(unsigned j=tid;j<n+c;j+=nt)out[j]=in[j<c?n-c+j:j-c];
#elif STAGE==8
    unsigned n=v[0],b=blockIdx.x;auto cp=reinterpret_cast<const uint32_t*>(p[1]);auto off=reinterpret_cast<const uint32_t*>(p[2]);auto in=reinterpret_cast<const IQ*>(p[0])+off[b]+cp[b];auto out=reinterpret_cast<IQ*>(p[3])+b*n;
    for(unsigned j=tid;j<n;j+=nt)out[j]=in[j];
#elif STAGE==9
    unsigned n=v[0],f=v[2],lo=v[3];if(i>=v[1]*f)return;unsigned b=i/f,j=i%f;auto in=reinterpret_cast<const IQ*>(p[0]);auto out=reinterpret_cast<IQ*>(p[1]);out[i]=in[b*n+(lo+j+n/2)%n];
#elif STAGE==10
    // Bluestein: multiply by chirp and zero-pad the batched input.
    unsigned m=v[0],n=v[1];if(i>=m*v[2])return;unsigned j=i%m,b=i/m;auto in=reinterpret_cast<const IQ*>(p[0]);auto chirp=reinterpret_cast<const IQ*>(p[1]);auto out=reinterpret_cast<IQ*>(p[2]);out[i]=j<n?mul(in[b*n+j],chirp[j],false):IQ{0,0};
#elif STAGE==11
    // Pointwise product of the two spectra; one kernel spectrum is shared.
    unsigned m=v[0];if(i>=m*v[1])return;auto x=reinterpret_cast<IQ*>(p[0]);auto b=reinterpret_cast<const IQ*>(p[1]);x[i]=mul(x[i],b[i%m],false);
#elif STAGE==12
    unsigned m=v[0],n=v[1];if(i>=n*v[2])return;unsigned j=i%n,b=i/n;auto in=reinterpret_cast<const IQ*>(p[0]);auto chirp=reinterpret_cast<const IQ*>(p[1]);auto out=reinterpret_cast<IQ*>(p[2]);out[i]=times(mul(in[b*m+j],chirp[j],false),a->f[0]);
#else
#error STAGE
#endif
}
