/* OAI Public License 1.1. Q15 stages 0–2 from Aerial-Vortex,
 * derived from XSAI/OAI oai_dfts_rvv.h; see NOTICE.md.
 */
#include <vx_spawn2.h>
#include "args.h"
struct QPair{uint32_t a,b;};
static inline int real(uint32_t x){return int16_t(x&65535);}
static inline int imag(uint32_t x){return int16_t(x>>16);}
static inline uint32_t pack(int r,int i){return (uint32_t(r)&65535)|(uint32_t(i)<<16);}
static inline int qclip(uint32_t x,unsigned s){int y=int32_t(x+(1u<<(s-1)))>>s;return y>32767?32767:y< -32768?-32768:y;}
static inline QPair qbf(uint32_t a,uint32_t b,uint32_t tw,bool inv,unsigned shift){
    int ar=real(a),ai=imag(a),br=real(b),bi=imag(b),wr=real(tw),wi=imag(tw);if(inv)wi=-wi;
    uint32_t tr=uint32_t(br*wr)-uint32_t(bi*wi),ti=uint32_t(br*wi)+uint32_t(bi*wr),xr=uint32_t(ar*32767),xi=uint32_t(ai*32767);
    return {pack(qclip(xr+tr,shift),qclip(xi+ti,shift)),pack(qclip(xr-tr,shift),qclip(xi-ti,shift))};}
static inline uint32_t qscale(uint32_t x,bool s){return s?pack(qclip(uint32_t(real(x)*23170),15),qclip(uint32_t(imag(x)*23170),15)):x;}

template<unsigned WIDTH>static inline void qlocal(uint32_t* x,const uint32_t* tw,bool inv){
    constexpr unsigned half=WIDTH/2,shift=WIDTH<=32?16:15;
    for(unsigned k=threadIdx.x;k<128;k+=blockDim.x){unsigned j=k%half,a=(k/half)*WIDTH+j;auto p=qbf(x[a],x[a+half],tw[j*(2048/WIDTH)],inv,shift);x[a]=p.a;x[a+half]=p.b;}
    __syncthreads();
}
__kernel void kernel_main(FftArg* __UNIFORM__ a){auto p=a->p;auto v=a->v;unsigned tid=threadIdx.x,nt=blockDim.x,i=blockIdx.x*nt+tid;
#if STAGE==0
    // Eight independent 256-point tiles per transform; bit reversal on load.
    auto in=reinterpret_cast<const uint32_t*>(p[0]);auto tw=reinterpret_cast<const uint32_t*>(p[1]);auto rev=reinterpret_cast<const uint32_t*>(p[2]);auto out=reinterpret_cast<uint32_t*>(p[3]);auto x=reinterpret_cast<uint32_t*>(__local_mem());
    unsigned b=blockIdx.x/8,seg=blockIdx.x%8,base=seg*256;for(unsigned j=tid;j<256;j+=nt)x[j]=in[b*2048+rev[base+j]];__syncthreads();
    bool inv=v[0];qlocal<2>(x,tw,inv);qlocal<4>(x,tw,inv);qlocal<8>(x,tw,inv);qlocal<16>(x,tw,inv);qlocal<32>(x,tw,inv);qlocal<64>(x,tw,inv);qlocal<128>(x,tw,inv);qlocal<256>(x,tw,inv);
    for(unsigned j=tid;j<256;j+=nt)out[b*2048+base+j]=x[j];
#elif STAGE==1
    // Fuse the 512 and 1024 widths. One lane owns four independent words.
    if(i>=v[1]*512)return;auto data=reinterpret_cast<uint32_t*>(p[0])+(i/512)*2048;auto tw=reinterpret_cast<const uint32_t*>(p[1]);unsigned j=i%256,base=(i%512)/256*1024;auto x=data+base+j;bool inv=v[0];
    auto u=qbf(x[0],x[256],tw[4*j],inv,15),w=qbf(x[512],x[768],tw[4*j],inv,15);
    auto l=qbf(u.a,w.a,tw[2*j],inv,15),h=qbf(u.b,w.b,tw[2*(j+256)],inv,15);x[0]=l.a;x[256]=h.a;x[512]=l.b;x[768]=h.b;
#elif STAGE==2
    if(i>=v[1]*1024)return;auto x=reinterpret_cast<const uint32_t*>(p[0])+(i/1024)*2048;auto tw=reinterpret_cast<const uint32_t*>(p[1]);auto out=reinterpret_cast<uint32_t*>(p[2])+(i/1024)*2048;unsigned j=i%1024;auto z=qbf(x[j],x[j+1024],tw[j],v[0],15);out[j]=qscale(z.a,v[2]);out[j+1024]=qscale(z.b,v[2]);
#else
#error STAGE must be 0..2
#endif
}
