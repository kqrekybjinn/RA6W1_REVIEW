/* Temporal keyword and rhyme heads share the MFCC scratch buffer.
 * Run only after endpoint detection, before the next frame or DTW. */
#pragma once
#include "voice_weights.h"

typedef struct {
    float word;
    bool repeated;
} vw_prediction_t;

static float vw_dot(const float *x,const int8_t *w,unsigned n)
{
    float z=0;
    for (unsigned i=0;i<n;i++) z+=x[i]*w[i];
    return z;
}

/* Same padding as the training convolution, time-major throughout. */
static void vw_conv(const float *src,float *dst,unsigned frames,unsigned in,unsigned out,
                    unsigned width,unsigned stride,const int8_t *w,const float *scale,const float *bias)
{
    for (unsigned t=0;t<frames;t+=stride) {
        unsigned left=t<width/2 ? width/2-t : 0;
        unsigned right=t+width/2>=frames ? t+width/2+1-frames : 0;
        const float *x=src+(t+left-width/2)*in;
        for (unsigned o=0;o<out;o++) {
            float s=vw_dot(x,w+(o*width+left)*in,(width-left-right)*in)*scale[o]+bias[o];
            *dst++=s>0?s:0;
        }
    }
}

static vw_prediction_t vw_predict(const vk_phrase_t *p)
{
    float *a=vk_work.net.a,*b=vk_work.net.b;
    /* Map the complete word to 48 frames, removing part of the channel mean. */
    for (unsigned j=0;j<VK_COEFFS;j++) {
        float sum=0;
        for (unsigned i=0;i<48;i++) {
            int pos=(int)((2*i+1)*p->n)-48;
            if (pos<0) pos=0;
            unsigned lo=(unsigned)pos/96;
            unsigned hi=lo+1<p->n ? lo+1 : lo;
            float v=p->frame[lo][j]+(p->frame[hi][j]-p->frame[lo][j])*(pos%96)*(1.0f/96);
            a[i*VK_COEFFS+j]=v;
            sum+=v;
        }
        for (unsigned i=0;i<48;i++) {
            float *v=a+i*VK_COEFFS+j;
            *v=(*v-sum*(0.65f/48))*(1.0f/12);
        }
    }
    vw_conv(a,b,48,12,16,5,2,vw0_w,vw0_s,vw0_b);
    vw_conv(b,a,24,16,24,5,2,vw1_w,vw1_s,vw1_b);
    vw_conv(a,b,12,24,32,3,1,vw2_w,vw2_s,vw2_b);
    /* CTC collapse of blank, (i)ao, uei and other. */
    unsigned prev=0,seq=0;
    for (unsigned i=0;i<12;i++) {
        unsigned id=0;
        float best=0;
        for (unsigned j=0;j<4;j++) {
            float s=vw_dot(b+i*32,vw_rhyme_w+j*32,32)*vw_rhyme_s[j]+vw_rhyme_b[j];
            if (!j || s>best) { best=s; id=j; }
        }
        if (id && id!=prev) seq=seq*4+id;
        prev=id;
    }
    vw_conv(b,a,12,32,32,3,2,vw3_w,vw3_s,vw3_b);
    float word=vw_dot(a,vw_word_w,192)*vw_word_s[0]+vw_word_b[0];
    return (vw_prediction_t){word,seq==0x66u}; /* 01 10 01 10 = iao uei iao uei */
}

/* A single rhyme pair is insufficient. A clear whole-word match can tolerate
 * a missed vowel. In the borderline band require the complete repeated pair. */
static bool vw_accept(vw_prediction_t s,unsigned distance)
{
    return s.word>=6.0f || (s.repeated && s.word>=(distance<=29 ? -3.0f : 1.5f));
}
