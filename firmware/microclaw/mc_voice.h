/* BTN2 teaches one wake word. Listening, training and power tests share the console. */
#define VK_WAKE_ONLY
#include "voice_kws.h"
#include "voice_pattern.h"
#include "voice_font.h"
#include "voice_store.h"
#include "mbedtls/platform_util.h"
#include "voice_audio.h"

static vk_model_t voice_model;
static vk_detector_t voice_detector;
static bool voice_enabled,voice_cancel_button;
static enum { TRAIN_WAKE, LISTEN_ONCE, LISTEN_AUTO } voice_mode;

/* Keep the existing network, clock and output indicators on screen. */
static TickType_t voice_drawn;
static bool voice_message;
static void voice_show(const char *text)
{
    if (!oled_ready) return;
    uint8_t row[2][76]={{0}};
    unsigned x=2;
    while (*text && x+14<=76) {
        unsigned len=(unsigned char)*text<128?1u:3u;
        unsigned glyph=0;
        while (memcmp(voice_chars[glyph],text,len)) glyph++;
        for (unsigned j=0;j<14;j++) {
            uint16_t col=voice_bitmap[glyph][j];
            row[0][x]=(uint8_t)col; row[1][x++]=(uint8_t)(col>>8);
        }
        text+=len;
    }
    for (unsigned i=0;i<2;i++) oled_span(4+i,52,row[i],76);
    oled_rows[2]=OLED_MIC;
    voice_drawn=xTaskGetTickCount();
    voice_message=true;
}

static bool voice_caption(TickType_t now)
{
    if (mc_voice_state==VOICE_IDLE && !voice_session && now-voice_drawn>=pdMS_TO_TICKS(2800)) voice_message=false;
    return voice_message;
}

enum { VOICE_RING=2048 };
static int16_t voice_pcm[VOICE_RING];
static volatile unsigned voice_head,voice_tail;
static volatile bool voice_lost;

void voice_rx_isr(void);
BSP_PLACE_IN_SECTION(BSP_SECTION_CODE_IN_RAM)
void voice_rx_isr(void)
{
    int16_t sample=(int16_t)(DAI->DAI_RX1_REG>>16);
    (void)DAI->DAI_RX2_REG;
    unsigned h=voice_head;
    if (h-voice_tail==VOICE_RING) { voice_lost=true; return; }
    voice_pcm[h&(VOICE_RING-1)]=sample;
    __DMB();
    voice_head=h+1;
}

static const char *voice_frame(int16_t *pcm)
{
    uint32_t start=ra_uptime_ms();
    for (;;) {
        if (voice_lost || ra_uptime_ms()-start>120u) return "采音异常";
        if (!(GPIO->P0_DATA_REG&(1u<<11))) {
            voice_cancel_button=true;
            voice_enabled=false;
            return "已暂停";
        }
#ifdef MC_VTEST
        if (mc_cv_pending) return "已停止";
#endif
        if (SEGGER_RTT_HASDATA(0) || mc_status_requested || !oled_outputs_off()) return "已停止";
        if (voice_head-voice_tail>=VK_SAMPLES) break;
        vTaskDelay(1);
    }
    __DMB();
    for (unsigned i=0;i<VK_SAMPLES;i++) pcm[i]=voice_pcm[(voice_tail+i)&(VOICE_RING-1)];
    __DMB();
    voice_tail+=VK_SAMPLES;
    mc_check_button();
    mc_radio_watch();
    mc_oled_poll(true);
    return NULL;
}

/* Discard the wake audio. Keep 100 ms of post-prompt lead-in for weak consonants. */
static const char *voice_question(unsigned until)
{
    if (!mc_voice_online()) return "网络未连";
    voice_audio_t *a=&mc_voice_audio;
    voice_encoder_t enc={0};
    int16_t lead[5][VK_SAMPLES];
    unsigned index=0,voiced=0,quiet=0;
    voice_show("请说问题");
    voice_tail=voice_head;
    mc_write("[VOICE] question ready\r\n");
    const char *result="超时退出";
    for (unsigned frame=voice_detector.frames;voiced || frame<until;frame++) {
        int16_t *pcm=lead[index%5];
        const char *stop=voice_frame(pcm);
        if (stop) { result=stop; break; }
        float power=vk_power(pcm);
        bool speech=power>3600 && power>voice_detector.noise*(voiced?3.0f:4.0f);
        index++;
        if (!voiced && !speech) continue;
        if (!voiced) {
            for (unsigned i=index>5?index-5:0;i+1<index;i++)
                if (!voice_encode(a,&enc,lead[i%5])) return "内存不足";
        }
        if (speech) {voiced++; quiet=0;}
        else quiet++;
        if (!voice_encode(a,&enc,pcm)) {result="内存不足";break;}
        if (quiet>=35) {
            if (voiced<10) {
                /* A click alone must not open a cloud request. */
                voiced=quiet=index=a->bytes=a->peak=0;
                enc=(voice_encoder_t){0};
                continue;
            }
            a->bytes-=25*VOICE_FRAME_BYTES; /* Leave 200 ms of end silence. */
            mbedtls_platform_zeroize(lead,sizeof lead);
            return "正在识别";
        }
        if (a->bytes==VOICE_AUDIO_MAX) {result="问题太长";break;}
    }
    mbedtls_platform_zeroize(lead,sizeof lead);
    voice_release(a);
    return result;
}

static void voice_capture(void)
{
    unsigned saved=NVIC_GetPriority(DAI_RX_IRQn), until=0, worst=0, score=0;
    vk_detector_t *d=&voice_detector;
    memset(d,0,sizeof *d);
    d->recognize=voice_mode!=TRAIN_WAKE;
    voice_head=voice_tail=0;
    voice_lost=false;
    NVIC_SetPriority(DAI_RX_IRQn,2);
    NVIC_ClearPendingIRQ(DAI_RX_IRQn);
    NVIC_EnableIRQ(DAI_RX_IRQn);
    uint32_t start=ra_uptime_ms();
    const char *result="超时退出";
    while (voice_mode==LISTEN_AUTO || ra_uptime_ms()-start<15000u) {
        int16_t pcm[VK_SAMPLES];
        const char *stop=voice_frame(pcm);
        if (stop) {result=stop;break;}
        unsigned t=ra_cycles();
        int event=vk_feed(d,pcm);
        unsigned cycles=ra_cycles()-t;
        if (cycles>worst) worst=cycles;
        if (d->frames==VK_QUIET) {
            voice_show(voice_mode==TRAIN_WAKE?"录小瑞小瑞":"说小瑞小瑞");
            mc_write(voice_mode==TRAIN_WAKE?"[VOICE] ready wake\r\n":"[VOICE] ready listen\r\n");
        }
        if (event==VK_PENDING || event==VK_NOISY) continue;
        if (event==VK_LONG) {
            if (voice_mode==TRAIN_WAKE) {result="请重试";break;}
            continue;
        }
        if (voice_mode==TRAIN_WAKE) {
            bool ok=!voice_lost && vk_learn(&voice_model,VK_WAKE,&d->word);
            SEGGER_RTT_printf(0,"[VOICE] train=wake count=%u accepted=%u\r\n",
                              voice_model.count[VK_WAKE],(unsigned)ok);
            result=!ok?"请重试":voice_model.count[VK_WAKE]==1?"再按重说":"正在保存";
            break;
        }
        int found=vk_match(&voice_model,&d->word,&score);
        vw_prediction_t s=vw_predict(&d->word);
        if (vw_accept(s,score)) found=VK_WAKE;
        SEGGER_RTT_printf(0,"[VOICE] candidate n=%u distance=%u rhyme=%u word_x10=%d\r\n",
                          d->word.n,score,(unsigned)s.repeated,(int)(s.word*10));
        int id=vk_gate(found,d->frames,&until);
        d->word.n=0;
        if (id==VK_WAKE) {
            SEGGER_RTT_printf(0,"[VOICE] wake distance=%u\r\n",score);
            result=voice_question(until);
            break;
        }
    }
    NVIC_DisableIRQ(DAI_RX_IRQn);
    NVIC_SetPriority(DAI_RX_IRQn,saved);
    unsigned frames=d->frames;
    memset(d,0,sizeof *d);
    memset(voice_pcm,0,sizeof voice_pcm);
#ifdef MC_VTEST
    if (mc_cv_pending) voice_message=false;
    else
#endif
        voice_show(result);
    SEGGER_RTT_printf(0,"[VOICE] frames=%u elapsed_ms=%u max_feature_cycles=%u overrun=%u\r\n",
                      frames,ra_uptime_ms()-start,worst,(unsigned)voice_lost);
}

static void voice_run(void)
{
    if (mc_eco || !oled_outputs_off() || mc_voice_state!=VOICE_IDLE) {
        mc_write("[VOICE] busy or eco mode\r\n");
        return;
    }
    voice_message=false;
    voice_session=true;
    bool started=mc_mic_probe();
    voice_session=false;
    if (!started) {
        voice_enabled=false;
        voice_show("采音异常");
        return;
    }
    if (voice_mode==TRAIN_WAKE && voice_model.count[VK_WAKE]==2) {
        voice_enabled=wake_save(&voice_model);
        if (!voice_enabled) voice_model.count[VK_WAKE]=1;
        voice_show(voice_enabled?"唤醒已存":"保存失败");
    }
    if (voice_lost) {
        voice_release(&mc_voice_audio);
        voice_show("采音异常");
    } else if (mc_voice_audio.bytes) {
        mc_voice_submit();
    }
}

static void mc_voice_init(void)
{
    if (RM_MAP_PERSISTANT_W_get_ctrl()) voice_enabled=wake_load(&voice_model);
}

static void mc_voice_button(void)
{
    static bool down;
    static TickType_t pressed;
    static enum voice_state last;
    enum voice_state state=mc_voice_state;
    if (state!=last) {
        last=state;
        switch (state) {
        case VOICE_IDLE: break;
        case VOICE_PENDING: case VOICE_TRANSCRIBING: voice_show("正在识别"); break;
        case VOICE_ANSWERING: voice_show("正在回答"); break;
        case VOICE_SENT: voice_show("已发飞书"); break;
        case VOICE_OFFLINE: voice_show("网络未连"); break;
        case VOICE_NO_TEXT: voice_show("请重说"); break;
        case VOICE_ASR_ERROR: voice_show("识别失败"); break;
        case VOICE_SEND_ERROR: voice_show("发送失败"); break;
        case VOICE_AI_ERROR: voice_show("回答失败"); break;
        case VOICE_CHANGED: voice_show("设置已改"); break;
        case VOICE_CHANGED_UNSENT: voice_show("已改未发"); break;
        case VOICE_REJECTED: voice_show("设置未改"); break;
        }
        if (state>=VOICE_SENT) mc_voice_state=VOICE_IDLE;
    }
    if (voice_cancel_button) {
        if (GPIO->P0_DATA_REG&(1u<<11)) voice_cancel_button=false;
        return;
    }
    TickType_t now=xTaskGetTickCount();
    if (!(GPIO->P0_DATA_REG&(1u<<11))) {
        if (!down) {pressed=now; down=true;}
        return;
    }
    if (down) {
        down=false;
        if (now-pressed<pdMS_TO_TICKS(70) || now-pressed>pdMS_TO_TICKS(2000)) return;
        if (voice_model.count[VK_WAKE]<2) {
            voice_mode=TRAIN_WAKE;
            voice_run();
            return;
        }
        voice_enabled=!voice_enabled;
        if (!voice_enabled) {voice_show("已暂停");return;}
        voice_message=false;
    }
    if (voice_enabled && !voice_message && !mc_eco && oled_outputs_off() &&
        state==VOICE_IDLE && !SEGGER_RTT_HASDATA(0) && !mc_status_requested) {
        voice_mode=LISTEN_AUTO;
        voice_run();
    }
}

static void mc_voice_command(const char *line)
{
    if (!strcmp(line,"voice clear")) {
        voice_enabled=false;
        if (!wake_clear()) {voice_show("清除失败");return;}
        memset(&voice_model,0,sizeof voice_model);
        voice_show("已清除");
        mc_write("[VOICE] wake cleared\r\n");
        return;
    }
    if (!strcmp(line,"voice off")) {
        voice_enabled=false;
        voice_show("已暂停");
        mc_write("[VOICE] paused\r\n");
        return;
    }
    if (!strcmp(line,"voice train wake")) {
        if (voice_model.count[VK_WAKE]==2) {mc_write("[VOICE] already trained\r\n");return;}
        voice_mode=TRAIN_WAKE;
        voice_run();
        return;
    }
    if (!strcmp(line,"voice listen") || !strcmp(line,"voice on")) {
        if (voice_model.count[VK_WAKE]!=2) {mc_write("[VOICE] voice train wake x2: 小瑞小瑞\r\n");return;}
        voice_enabled=!strcmp(line,"voice on");
        voice_mode=voice_enabled?LISTEN_AUTO:LISTEN_ONCE;
        voice_run();
        return;
    }
    mc_write("[VOICE] wake=小瑞小瑞  voice train wake  voice on|off|listen|clear\r\n");
    SEGGER_RTT_printf(0,"[VOICE] wake=%u/2 enabled=%u state=%u\r\n",
                      voice_model.count[VK_WAKE],(unsigned)voice_enabled,(unsigned)mc_voice_state);
}
