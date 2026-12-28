/* Voice has its own task and TLS client. The IM socket is not a prerequisite. */
#include "voice_audio.h"

volatile enum voice_state mc_voice_state;
voice_audio_t mc_voice_audio;
static TaskHandle_t voice_worker_handle;
static TickType_t voice_submitted;

bool mc_voice_online(void)
{
    return online && clock_synced && bot.key[0] && voice_worker_handle;
}

void mc_voice_submit(void)
{
    voice_submitted=xTaskGetTickCount();
    mc_voice_state=VOICE_PENDING;
    xTaskNotifyGive(voice_worker_handle);
}

#define VOICE_BOUNDARY "----RA6W1SpeechUpload"
static bool voice_upload(struct client *c,const voice_audio_t *a)
{
    static const char lead[]="--" VOICE_BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"question.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n";
    static const char end[]="\r\n--" VOICE_BOUNDARY "--\r\n";
    uint8_t wav[44];
    voice_wav(wav,a->bytes);
    unsigned length=sizeof lead-1+sizeof wav+a->bytes*4+sizeof end-1;
    int n=snprintf(c->buf,c->capacity,"POST /v1/tools/asr HTTP/1.1\r\n"
        "Host: api.deepseek.com\r\nAuthorization: Bearer %s\r\n"
        "Content-Type: multipart/form-data; boundary=" VOICE_BOUNDARY "\r\n"
        "Content-Length: %u\r\nConnection: close\r\n\r\n%s",bot.key,length,lead);
    if (n<=0 || (size_t)n>=c->capacity || !tls_write(c,c->buf,(size_t)n) ||
        !tls_write(c,wav,sizeof wav)) return false;
    voice_ima_t decoder={0};
    unsigned gain=1;
    while (gain<16 && a->peak*gain<=15000) gain*=2;
    for (unsigned i=0;i<a->bytes;) {
        unsigned used=0;
        while (i<a->bytes && used+4<=c->capacity) {
            uint8_t pair=a->block[i/VOICE_BLOCK][i%VOICE_BLOCK];
            i++;
            for (unsigned j=0;j<8;j+=4) {
                int16_t sample=(int16_t)(voice_decode(&decoder,(pair>>j)&15)*(int)gain);
                c->buf[used++]=(char)(sample&255);
                c->buf[used++]=(char)((uint16_t)sample>>8);
            }
        }
        if (!tls_write(c,c->buf,used)) return false;
    }
    return tls_write(c,end,sizeof end-1) && http_read(c,false);
}

static enum voice_state voice_transcribe(char question[QUESTION_CAP])
{
    struct client *c=tls_connect("api.deepseek.com",3072);
    if (!c) return VOICE_ASR_ERROR;
    enum voice_state outcome=VOICE_ASR_ERROR;
    if (voice_upload(c,&mc_voice_audio)) {
        char *json=http_payload(c->buf);
        cJSON *root=json?cJSON_ParseWithOpts(json,NULL,true):NULL;
        const char *text=STR(root,"text");
        if (text && strlen(text)<QUESTION_CAP) {
            strcpy(question,text);
            outcome=*text?VOICE_ANSWERING:VOICE_NO_TEXT;
        }
        SEGGER_RTT_printf(0,"[VOICE] asr http=%d text_bytes=%u\r\n",
                          atoi(c->buf+9),(unsigned)(text?strlen(text):0));
        cJSON_Delete(root);
    } else
        SEGGER_RTT_WriteString(0,"[VOICE] audio transfer failed\r\n");
    tls_close(c);
    return outcome;
}

static void voice_cloud(void)
{
    char question[QUESTION_CAP],answer[REPLY_CAP];
    mc_supply_t before;
    supply_snapshot(&before);
    mc_voice_state=VOICE_TRANSCRIBING;
    SEGGER_RTT_printf(0,"[VOICE] post_wake_ms=%u\r\n",mc_voice_audio.bytes/4);
    enum voice_state result=mc_voice_online()?voice_transcribe(question):VOICE_OFFLINE;
    voice_release(&mc_voice_audio);
    if (result==VOICE_ANSWERING) {
        mc_voice_state=VOICE_ANSWERING;
        /* Only the bounded bench grammar can write settings. The LLM cannot. */
        int action=supply_chat(question,answer,sizeof answer,before,
                               xTaskGetTickCount()-voice_submitted<pdMS_TO_TICKS(10000));
        bool ok=action || respond(question,answer,sizeof answer,0);
        bool sent=feishu_text(NULL,answer);
        if (action==1) result=sent?VOICE_CHANGED:VOICE_CHANGED_UNSENT;
        else if (action<0) result=VOICE_REJECTED;
        else result=!sent?VOICE_SEND_ERROR:ok?VOICE_SENT:VOICE_AI_ERROR;
        mbedtls_platform_zeroize(question,sizeof question);
        mbedtls_platform_zeroize(answer,sizeof answer);
    }
    SEGGER_RTT_printf(0,"[VOICE] completed=%u heap_min=%u stack_min=%u\r\n",
                      (unsigned)result,(unsigned)xPortGetMinimumEverFreeHeapSize(),
                      (unsigned)uxTaskGetStackHighWaterMark(NULL)*sizeof(StackType_t));
    mc_voice_state=result;
}

static void voice_worker(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
        voice_cloud();
    }
}

static void voice_worker_start(void)
{
    static StaticTask_t task;
    static StackType_t stack[3072];
    voice_worker_handle=xTaskCreateStatic(voice_worker,"asr",3072,NULL,
                                        tskIDLE_PRIORITY+1,stack,&task);
}
