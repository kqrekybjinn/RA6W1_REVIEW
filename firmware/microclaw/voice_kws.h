/* Local speaker-dependent phrase recognition. One stream, no audio retained.
 * 16 kHz PCM16, non-overlapping 20 ms frames. Both enrolments must agree. */
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum { VK_SAMPLES=320, VK_COEFFS=12, VK_FRAMES=96, VK_GAP=12, VK_QUIET=15 };
enum { VK_WAKE, VK_STATUS, VK_UPTIME, VK_MEMORY, VK_NETWORK, VK_WORDS };
enum { VK_NONE=-1, VK_PENDING=-2, VK_REJECT=-3, VK_LONG=-4, VK_NOISY=-5 };
#ifdef VK_WAKE_ONLY
enum { VK_CLASSES=1 };
#else
enum { VK_CLASSES=VK_WORDS };
#endif

typedef struct {
    unsigned n;
    int8_t frame[VK_FRAMES][VK_COEFFS];
} vk_phrase_t;

typedef struct {
    vk_phrase_t ref[VK_CLASSES][2];
    unsigned count[VK_CLASSES];
} vk_model_t;

typedef struct {
    vk_phrase_t word;
    unsigned frames, voiced, quiet;
    float noise;
    bool overflow,recognize;
} vk_detector_t;

/* Scratch is used sequentially by the signal task, never by the audio ISR. */
static union {
    struct { float re[512],im[512]; } fft;
    struct { float a[48*VK_COEFFS], b[24*16]; } net;
    uint32_t cost[2][VK_FRAMES+1];
} vk_work;

static void vk_mfcc(const int16_t *pcm, int8_t *out)
{
    const float pi=3.14159265f;
    float *re=vk_work.fft.re,*im=vk_work.fft.im;
    memset(&vk_work.fft,0,sizeof vk_work.fft);
    /* Hann window and bit-reversed input for a radix-2 FFT. */
    float ca=cosf(2*pi/(VK_SAMPLES-1)),sa=sinf(2*pi/(VK_SAMPLES-1)),cx=1,sx=0;
    for (unsigned i=1,j=0;i<VK_SAMPLES;i++) {
        unsigned k=256;
        while (j&k) { j^=k; k>>=1; }
        j|=k;
        float t=cx*ca-sx*sa;
        sx=sx*ca+cx*sa; cx=t;
        re[j]=(float)pcm[i]*(0.5f-0.5f*cx);
    }
    for (unsigned half=1;half<512;half*=2) {
        float a=cosf(pi/(float)half), b=-sinf(pi/(float)half), c=1, s=0;
        for (unsigned k=0;k<half;k++) {
            for (unsigned i=k;i<512;i+=2*half) {
                unsigned j=i+half;
                float r=c*re[j]-s*im[j], q=s*re[j]+c*im[j];
                re[j]=re[i]-r; im[j]=im[i]-q;
                re[i]+=r; im[i]+=q;
            }
            float t=c*a-s*b;
            s=s*a+c*b; c=t;
        }
    }
    /* 20 triangular filters, equally spaced on the mel scale, ~94-7500 Hz. */
    static const unsigned edge[]={3,6,9,13,17,22,27,33,39,47,55,64,74,85,98,112,128,146,166,188,212,240};
    float band[20],peak=1;
    for (unsigned k=0;k<20;k++) {
        unsigned l=edge[k],m=edge[k+1],h=edge[k+2];
        float energy=1;
        for (unsigned i=l+1;i<h;i++) {
            float w=i<m?(float)(i-l)/(float)(m-l):(float)(h-i)/(float)(h-m);
            energy+=w*(re[i]*re[i]+im[i]*im[i]);
        }
        band[k]=energy;
        if (energy>peak) peak=energy;
    }
    /* Downweight the noise floor, omit gain and quantize DCT-II at 8 units. */
    for (unsigned i=0;i<20;i++) band[i]=logf(band[i]+peak*0.015f);
    for (unsigned k=1;k<=VK_COEFFS;k++) {
        float angle=pi*(float)k/20.0f;
        float a=2*cosf(angle), u=cosf(angle*0.5f), v=u, value=0;
        for (unsigned i=0;i<20;i++) {
            value+=u*band[i];
            float t=a*u-v; v=u; u=t;
        }
        long q=lrintf(value*2.52982213f);
        out[k-1]=(int8_t)(q<-127?-127:q>127?127:q);
    }
}

/* Steady tones, slow sweeps and stationary noise must not become templates.
 * Compare the across-frame variance and first differences without division. */
static bool vk_dynamic(const vk_phrase_t *p,unsigned min_variance)
{
    unsigned variation=0,change=0;
    for (unsigned k=0;k<VK_COEFFS;k++) {
        int sum=0,sq=0;
        for (unsigned i=0;i<p->n;i++) {
            int x=p->frame[i][k];
            sum+=x; sq+=x*x;
            if (i) {
                int d=x-p->frame[i-1][k];
                change+=(unsigned)(d*d);
            }
        }
        variation+=(unsigned)sq*p->n-(unsigned)(sum*sum);
    }
    return variation>=min_variance*VK_COEFFS*p->n*p->n && change>=8*VK_COEFFS*p->n;
}

/* Mean-square power after removing the frame's DC offset. */
static float vk_power(const int16_t *pcm)
{
    float sum=0,sq=0;
    for (unsigned i=0;i<VK_SAMPLES;i++) {
        float x=(float)pcm[i];
        sum+=x; sq+=x*x;
    }
    return (sq-sum*sum/VK_SAMPLES)/VK_SAMPLES;
}

/* Calibrate the floor before speaking. Silence alone cannot produce a match.
 * Endpoints are separated by 240 ms. Discard an overlong word in its entirety. */
static int vk_feed(vk_detector_t *d,const int16_t *pcm)
{
    float power=vk_power(pcm);
    if (++d->frames<=VK_QUIET) {
        d->noise+=power/VK_QUIET;
        return VK_PENDING;
    }
    bool loud=power>3600 && power>d->noise*(d->voiced?3.0f:4.0f);
    if (loud) { d->voiced++; d->quiet=0; }
    else if (!d->voiced) {
        /* Keep up to 100 ms of weak initial consonants (e.g. 查, 剩).
         * They do not start or extend a voiced event on their own. */
        if (power>900 && power>d->noise*1.3f) {
            if (d->word.n==5) {
                memmove(d->word.frame,d->word.frame+1,4*sizeof d->word.frame[0]);
                d->word.n--;
            }
            vk_mfcc(pcm,d->word.frame[d->word.n++]);
        } else d->word.n=0;
        d->noise+=(power-d->noise)*0.03f;
        return VK_PENDING;
    } else if (++d->quiet==VK_GAP) {
        unsigned n=d->voiced;
        d->voiced=d->quiet=0;
        if (d->overflow) {
            d->overflow=false; d->word.n=0;
            return VK_LONG;
        }
        if (n<10) { d->word.n=0; return VK_NOISY; }
        d->word.n-=VK_GAP-1;
        /* Quieter consonants can reach the classifier. Keep enrolment strict. */
        if (!vk_dynamic(&d->word,d->recognize?20u:35u)) { d->word.n=0; return VK_NOISY; }
        return 0;
    }
    if (d->word.n<VK_FRAMES) vk_mfcc(pcm,d->word.frame[d->word.n++]);
    else d->overflow=true;
    return VK_PENDING;
}

/* Symmetric DTW. Diagonal steps cost twice as much, making every complete
 * path have the same total weight. Restrict time warping to a local band. */
static unsigned vk_distance(const vk_phrase_t *a,const vk_phrase_t *b)
{
    if (a->n*5<b->n*3 || b->n*5<a->n*3) return 1000000;
    uint32_t *prev=vk_work.cost[0],*cur=vk_work.cost[1];
    const uint32_t inf=UINT32_MAX/2;
    for (unsigned j=1;j<=b->n;j++) prev[j]=inf;
    prev[0]=0;
    for (unsigned i=1;i<=a->n;i++) {
        cur[0]=inf;
        for (unsigned j=1;j<=b->n;j++) {
            unsigned x=i*b->n,y=j*a->n;
            if ((x>y?x-y:y-x)>a->n*b->n/5) { cur[j]=inf; continue; }
            unsigned diff=0;
            for (unsigned k=0;k<VK_COEFFS;k++) {
                int t=a->frame[i-1][k]-b->frame[j-1][k];
                diff+=(unsigned)(t*t);
            }
            uint32_t step=prev[j]<cur[j-1]?prev[j]:cur[j-1];
            uint32_t diag=prev[j-1]+diff;
            cur[j]=diff+(step<diag?step:diag);
        }
        uint32_t *tmp=prev; prev=cur; cur=tmp;
    }
    return prev[b->n]/((a->n+b->n)*VK_COEFFS);
}

enum { VK_LIMIT=22, VK_MARGIN=8, VK_CLASS_SEPARATION=40 };

static bool vk_learn(vk_model_t *model, unsigned id, const vk_phrase_t *p)
{
    if (id>=VK_CLASSES || model->count[id]==2) return false;
    for (unsigned i=0;i<VK_CLASSES;i++) {
        for (unsigned j=0;j<model->count[i];j++) {
            unsigned d=vk_distance(p,&model->ref[i][j]);
            if (i==id ? d>VK_LIMIT : d<VK_CLASS_SEPARATION) return false;
        }
    }
    model->ref[id][model->count[id]++]=*p;
    return true;
}

/* MFCCs omit the gain coefficient. Noise tends to flatten the remaining
 * spectral contrasts, so measure their mean square relative to enrolment. */
static unsigned vk_contrast(const vk_phrase_t *p)
{
    unsigned sum=0;
    for (unsigned i=0;i<p->n;i++)
        for (unsigned j=0;j<VK_COEFFS;j++) {
            int c=p->frame[i][j];
            sum+=(unsigned)(c*c);
        }
    return sum/(p->n*VK_COEFFS);
}

static int vk_match(const vk_model_t *model,const vk_phrase_t *p,unsigned *score)
{
    unsigned best=1000000,second=1000000,wake_max=0;
    int id=VK_NONE;
    for (unsigned i=0;i<VK_CLASSES;i++) {
        if (model->count[i]!=2) continue;
        unsigned a=vk_distance(p,&model->ref[i][0]);
        unsigned b=vk_distance(p,&model->ref[i][1]);
        if (i==VK_WAKE) wake_max=a>b?a:b;
        unsigned d=(a+b)/2;
        if (d<best) { second=best; best=d; id=(int)i; }
        else if (d<second) second=d;
    }
    *score=best;
    if (second<best+VK_MARGIN) return VK_REJECT;
    if (id!=VK_WAKE) return best<=VK_LIMIT ? id : VK_REJECT;

    /* Keep clean near-sounding words out of the fuzzy band. Allow at most
     * two extra points, only when both templates agree and tempo is close. */
    if (best<=17) return VK_WAKE;
    if (best>24 || wake_max>25) return VK_REJECT;
    const vk_phrase_t *r=model->ref[VK_WAKE];
    unsigned span=r[0].n+r[1].n;
    if (best>VK_LIMIT && (p->n*3<span || p->n*3>2*span)) return VK_REJECT;
    unsigned ref=(vk_contrast(&r[0])+vk_contrast(&r[1]))/2;
    unsigned live=vk_contrast(p);
    /* Round the contrast allowance to the nearest whole distance point. */
    return live<ref && (best-17)*ref<=32*(ref-live)+ref/2 ? VK_WAKE : VK_REJECT;
}

/* One wake word opens one short read-only command window. Any failed
 * utterance closes it. A command alone cannot arm the listener. */
static int vk_gate(int id, unsigned frame, unsigned *until)
{
    if (id==VK_WAKE) {
        *until=frame+250;
        return VK_WAKE;
    }
    bool armed=*until && frame<=*until;
    *until=0;
    return armed && id>VK_WAKE && id<VK_CLASSES ? id : VK_REJECT;
}
