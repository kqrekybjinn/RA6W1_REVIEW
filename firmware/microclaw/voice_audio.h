/* A question is buffered locally as 8 kHz IMA ADPCM. Only the HTTPS
 * sender expands it to mono PCM16. One byte represents two samples. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

enum { VOICE_HZ=8000, VOICE_FRAME_BYTES=80, VOICE_BLOCK=VOICE_HZ/2, VOICE_AUDIO_MAX=VOICE_BLOCK*8 };
typedef struct {
    unsigned bytes,peak;
    uint8_t *block[8];
} voice_audio_t;

static inline void voice_release(voice_audio_t *a)
{
    for (unsigned i=0;i<8 && a->block[i];i++) {
        mbedtls_platform_zeroize(a->block[i],VOICE_BLOCK);
        vPortFree(a->block[i]);
    }
    memset(a,0,sizeof *a);
}
typedef struct { int value,index; } voice_ima_t;

static const int16_t voice_steps[89]={
    7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,
    88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,544,
    598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,
    2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,
    11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767
};

static inline int voice_decode(voice_ima_t *s,unsigned code)
{
    static const int8_t delta[]={-1,-1,-1,-1,2,4,6,8};
    int step=voice_steps[s->index],d=step>>3;
    if (code&4) d+=step;
    if (code&2) d+=step>>1;
    if (code&1) d+=step>>2;
    s->value+=code&8?-d:d;
    if (s->value>32767) s->value=32767;
    if (s->value< -32768) s->value=-32768;
    s->index+=delta[code&7];
    if (s->index<0) s->index=0;
    if (s->index>88) s->index=88;
    return s->value;
}

typedef struct {
    voice_ima_t ima;
    int16_t prev[2];
} voice_encoder_t;

static inline bool voice_encode(voice_audio_t *a,voice_encoder_t *e,const int16_t *pcm)
{
    /* Allocate one second at a time; a short question never needs 32 KB contiguous. */
    unsigned k=a->bytes/VOICE_BLOCK;
    if (!a->block[k]) {
        a->block[k]=pvPortMalloc(VOICE_BLOCK);
        if (!a->block[k]) return false;
    }
    uint8_t *out=a->block[k]+a->bytes%VOICE_BLOCK;
    /* Low-pass [1 3 3 1]/8 before decimating the 16 kHz microphone by two. */
    for (unsigned i=0;i<VOICE_FRAME_BYTES;i++) {
        unsigned pair=0;
        for (unsigned shift=0;shift<=4;shift+=4,pcm+=2) {
            int x=(e->prev[0]+3*e->prev[1]+3*pcm[0]+pcm[1])/8;
            e->prev[0]=pcm[0]; e->prev[1]=pcm[1];
            int diff=x-e->ima.value,step=voice_steps[e->ima.index];
            unsigned code=diff<0?8u:0u;
            if (diff<0) diff=-diff;
            for (unsigned bit=4;bit;bit>>=1,step>>=1) {
                if (diff>=step) {code|=bit; diff-=step;}
            }
            int y=voice_decode(&e->ima,code);
            unsigned level=(unsigned)(y<0?-y:y);
            if (level>a->peak) a->peak=level;
            pair|=code<<shift;
        }
        *out++=(uint8_t)pair;
    }
    a->bytes+=VOICE_FRAME_BYTES;
    return true;
}

static inline void voice_wav(uint8_t out[44],unsigned bytes)
{
    const uint8_t header[44]={
        'R','I','F','F',0,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,1,0,1,0,
        0x40,0x1f,0,0,0x80,0x3e,0,0,2,0,16,0,'d','a','t','a',0,0,0,0
    };
    memcpy(out,header,sizeof header);
    for (unsigned i=0;i<4;i++) {
        out[4+i]=(uint8_t)((bytes*4+36)>>(8*i));
        out[40+i]=(uint8_t)((bytes*4)>>(8*i));
    }
}

/* Only the network task may use the board's credentials and send replies. */
enum voice_state {
    VOICE_IDLE, VOICE_PENDING, VOICE_TRANSCRIBING, VOICE_ANSWERING,
    VOICE_SENT, VOICE_OFFLINE, VOICE_NO_TEXT, VOICE_ASR_ERROR, VOICE_SEND_ERROR, VOICE_AI_ERROR,
    VOICE_CHANGED, VOICE_CHANGED_UNSENT, VOICE_REJECTED
};
extern volatile enum voice_state mc_voice_state;
extern voice_audio_t mc_voice_audio;
bool mc_voice_online(void);
void mc_voice_submit(void);
