#include <stdint.h>
#include <string.h>
#include "ann_data.h"

/* The exporter folds asymmetric input zero points into each row bias.
 * INT8 values stored as signed halfwords for SMLAD, LiteRT single rounding. */
static inline void dense(const int16_t *x, int16_t *y, const int16_t *w,
    const int32_t *b,const int32_t *m,const int8_t *s,int offset,int cols,int rows)
{
    for (int i=0;i<rows;i++,w+=cols) {
        int32_t acc=b[i];
        for (int k=0;k<cols;k+=2) {
#if defined(__ARM_FEATURE_DSP)
            uint32_t a,c;
            memcpy(&a,x+k,4);
            memcpy(&c,w+k,4);
            __asm__("smlad %0,%1,%2,%0" :"+r"(acc):"r"(a),"r"(c));
#else
            for (int j=0;j<2;j++) acc+=x[k+j]*w[k+j];
#endif
        }
        /* s>=2: rounding bit lies in the high word of the signed product. */
        int32_t high=(int32_t)(((int64_t)acc*m[i])>>32);
        int32_t scaled=(((high>>(s[i]-2))+1)>>1)+offset;
#if defined(__ARM_FEATURE_DSP)
        __asm__("ssat %0,#8,%1":"=r"(scaled):"r"(scaled));
        y[i]=(int16_t)scaled;
#else
        y[i]=(int16_t)(scaled>127?127:scaled< -128?-128:scaled);
#endif
    }
}

#if defined(__arm__)
__attribute__((noinline,optimize("O3")))
#endif
static void ann(const int8_t *input,int8_t *logits)
{
    int16_t a[64],b[32],x[4],y[5];
    for (int i=0;i<4;i++) x[i]=input[i];
    dense(x,a,w0,b0,m0,s0,-128,4,64);
    dense(a,b,w1,b1,m1,s1,-128,64,32);
    dense(b,y,w2,b2,m2,s2,59,32,5);
    for (int i=0;i<5;i++) logits[i]=(int8_t)y[i];
}
