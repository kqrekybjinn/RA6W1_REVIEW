/* SSD1306, 128x64, write-only 4-wire SPI. J201 right column.
 * D0 18, D1 20, D/C 26, CS 30. U16 must remain disconnected. */

#ifdef MC_POWER_PINS
/* J201-2, boot UART RX. Remove the 1-2 shunt before using this image. */
#define OLED_RES (1u << 0)
#define OLED_RES_MODE GPIO->P0_00_MODE_REG
#define OLED_RES_BUSY (OLED_RES_MODE != 0x2001)
#else
/* J201-16 on the original wiring. */
#define OLED_RES (1u << 7)
#define OLED_RES_MODE GPIO->P0_07_MODE_REG
#define OLED_RES_BUSY ((OLED_RES_MODE & ~0x200u) != 0x2000)
#endif
#define OLED_CLK (1u << 8)
#define OLED_DIN (1u << 9)
#define OLED_DC  (1u << 12)
#define OLED_CS  (1u << 13)

#include "mc_oled_labels.h"
#ifdef MC_VTEST
#include "mc_assistant.h"
#endif
bool mc_feishu_online(void);
bool mc_feishu_replying(void);
uint32_t mc_clock_utc(void);

static bool oled_probed, oled_ready, oled_redraw;
static uint8_t oled_rows[4];
static uint8_t oled_face[8][52];

static void oled_write(bool pixels, const uint8_t *data, unsigned n)
{
    if (pixels) GPIO->P0_SET_DATA_REG=OLED_DC;
    else GPIO->P0_RESET_DATA_REG=OLED_DC;
    GPIO->P0_RESET_DATA_REG=OLED_CS;
    for (unsigned i=0; i<n; i++) {
        for (unsigned mask=128; mask; mask>>=1) {
            if (data[i] & mask) GPIO->P0_SET_DATA_REG=OLED_DIN;
            else GPIO->P0_RESET_DATA_REG=OLED_DIN;
            R_BSP_SoftwareDelay(1,BSP_DELAY_UNITS_MICROSECONDS);
            GPIO->P0_SET_DATA_REG=OLED_CLK;
            R_BSP_SoftwareDelay(1,BSP_DELAY_UNITS_MICROSECONDS);
            GPIO->P0_RESET_DATA_REG=OLED_CLK;
        }
    }
    GPIO->P0_SET_DATA_REG=OLED_CS;
}

static void mc_oled_probe(void)
{
    oled_probed=true;
    if (!oled_ready) {
        /* WIFI_On assigns P0_13/P0_12 to factory reset and WPS.
         * Disable both falling-edge interrupts before switching to outputs. */
        if (OLED_RES_BUSY ||
            (GPIO->P0_08_MODE_REG & ~0x200u) != 0x2000 ||
            (GPIO->P0_09_MODE_REG & ~0x200u) != 0x2000 ||
            GPIO->P0_12_MODE_REG != 0x0100 || GPIO->P0_13_MODE_REG != 0x0100) {
            mc_write("[OLED] pins busy\r\n");
            return;
        }
        if (g_external_irq1.p_api->disable(g_external_irq1.p_ctrl) != FSP_SUCCESS ||
            g_external_irq2.p_api->disable(g_external_irq2.p_ctrl) != FSP_SUCCESS) {
            mc_write("[OLED] button IRQ disable failed\r\n");
            return;
        }
        GPIO->P0_SET_DATA_REG=OLED_CS|OLED_RES;
        GPIO->P0_RESET_DATA_REG=OLED_DC|OLED_CLK|OLED_DIN;
        GPIO->P0_13_MODE_REG=0x2300;
        GPIO->P0_12_MODE_REG=0x2300;
        GPIO->P0_08_MODE_REG=0x2300;
        GPIO->P0_09_MODE_REG=0x2300;
        OLED_RES_MODE=0x2300;
        oled_ready=true;
    }
    GPIO->P0_RESET_DATA_REG=OLED_RES;
    vTaskDelay(pdMS_TO_TICKS(10));
    GPIO->P0_SET_DATA_REG=OLED_RES;
    vTaskDelay(pdMS_TO_TICKS(10));
    static const uint8_t init[] = {
        0xae,0xd5,0x80,0xa8,63,0xd3,0,0x40,0x8d,0x14,0x20,2,
        0xa1,0xc8,0xda,0x12,0x81,0x70,0xd9,0xf1,0xdb,0x20,0xa4,0xa6
    };
    oled_write(false,init,sizeof init);
    oled_redraw=true;
}

static void oled_span(unsigned page, unsigned x, const uint8_t *p, unsigned n)
{
    uint8_t pos[]={(uint8_t)(0xb0u+page),(uint8_t)(x&15),(uint8_t)(0x10u+(x>>4))};
    oled_write(false,pos,sizeof pos);
    oled_write(true,p,n);
}

static void oled_row(unsigned row, uint8_t label)
{
    if (!oled_redraw && oled_rows[row]==label) return;
    oled_rows[row]=label;
    static const uint16_t icons[4][13]={
        {0x20,0x10,0x98,0x48,0x26c,0x1b6c,0x3b6c,0x1b6c,0x26c,0x48,0x98,0x10,0x20},
        {0x20,0x60,0xd0,0x90,0x1f90,0x808,0x688,0x248,0x424,0xe14,0x3c4,0x7e,0xe},
        {0x0,0x0,0x1c0,0x200,0x24fc,0x2502,0x3d02,0x2502,0x24fc,0x200,0x1c0,0x0,0x0},
        {0x0,0x3e0,0x410,0x808,0x800,0x1000,0x107e,0x1000,0x800,0x808,0x410,0x3e0,0x0},
    };
    for (unsigned half=0; half<2; ++half) {
        uint8_t px[76]={0x55};
        for (unsigned i=0;i<13;i++) px[i+4]=(uint8_t)(icons[row][i]>>(8*half));
        for (unsigned i=0;i<56;i++) px[i+20]=(uint8_t)(oled_captions[label][i]>>(8*half));
        oled_span(2*row+half,52,px,sizeof px);
    }
}

/* The four PWM pins and their timers must all be idle. This is a local
 * configuration indicator, not an electrical check of the gate drivers. */
static bool oled_outputs_off(void)
{
    TIMER_Type *const t[]={TIMER,(TIMER_Type *)TIMER2_BASE,
        (TIMER_Type *)TIMER3_BASE,(TIMER_Type *)TIMER4_BASE};
    for (unsigned i=0;i<4;i++)
        if (R32(GPIO_BASE+0x84u+4*i)!=0x2200 || (t[i]->TIMER_CTRL_REG&0x101) ||
            t[i]->TIMER_PWM_CTRL_REG) return false;
    return true;
}

static void oled_box(uint8_t face[8][52], unsigned x, unsigned y, unsigned w, unsigned h)
{
    for (unsigned j=y;j<y+h;j++)
        for (unsigned i=x;i<x+w;i++) face[j/8][i]|=(uint8_t)(1u<<(j%8));
}

static const uint8_t oled_digits[10][5]={
    {62,65,65,65,62},{0,66,127,64,0},{98,81,73,73,70},{34,65,73,73,54},
    {24,20,18,127,16},{39,69,69,69,57},{62,73,73,73,48},{1,113,9,5,3},
    {54,73,73,73,54},{6,73,73,73,62}
};
#ifdef MC_VTEST
/* SET = reference, OUT = filtered VO during the local CV window. */
static void oled_setpoint(unsigned row,uint16_t milli)
{
    static uint16_t shown[4];
    unsigned value=(milli+5u)/10u;
    if (!oled_redraw && oled_rows[row]==0xff && shown[row]==value) return;
    oled_rows[row]=0xff;
    shown[row]=(uint16_t)value;
    static const uint8_t letters[][5]={
        {38,73,73,73,50},{127,73,73,73,65},{1,1,127,1,1}, /* SET */
        {31,32,64,32,31},{62,65,65,65,62},{63,64,64,64,63} /* V O U */
    };
    uint8_t line[76]={0};
    memcpy(line+4,letters[row==1?4:0],5);
    memcpy(line+10,letters[row==1?5:1],5);
    memcpy(line+16,letters[2],5);
    if (value>=1000) memcpy(line+26,oled_digits[value/1000],5);
    memcpy(line+34,oled_digits[value/100%10],5);
    line[41]=line[42]=0x60;
    memcpy(line+46,oled_digits[value/10%10],5);
    memcpy(line+54,oled_digits[value%10],5);
    memcpy(line+65,letters[3],5);
    for (unsigned half=0;half<2;half++) {
        uint8_t px[76]={0x55};
        for (unsigned i=1;i<76;i++)
            for (unsigned bit=0;bit<8;bit++)
                if (line[i] & (1u<<((half*8+bit)/2))) px[i]|=(uint8_t)(1u<<bit);
        oled_span(2*row+half,52,px,sizeof px);
    }
}
#endif

static void oled_draw_face(uint32_t utc, unsigned phase)
{
    uint8_t next[8][52]={0};
    bool alert=oled_rows[3]==OLED_CHECK || oled_rows[0]==OLED_ERR;
    bool busy=oled_rows[1]==OLED_REPLY, listening=oled_rows[2]==OLED_MIC;
    bool happy=oled_rows[1]==OLED_UP || oled_rows[0]==OLED_AP || oled_rows[1]==0xff;
    bool blink=phase%28==20;
    /* Antenna, rounded shell and ear pads. */
    oled_box(next,24,6,3,6);
    oled_box(next,23,2,5,5);
    oled_box(next,22,3,7,3);
    oled_box(next,12,10,27,2);
    oled_box(next,12,45,27,2);
    for (unsigned side=0;side<2;side++) {
        unsigned x=side?43:6;
        oled_box(next,x,16,2,25);
        for (unsigned k=0;k<3;k++) {
            unsigned a=side?38+k*2:10-k*2;
            oled_box(next,a,11+2*k,3,3);
            oled_box(next,a,43-2*k,3,3);
        }
        oled_box(next,side?46:2,23,3,11);
        oled_box(next,side?45:3,21,3,15);
        x=side?32:14;
        if (blink) oled_box(next,x-1,26,8,2);
        else if (alert) {
            for (unsigned k=0;k<6;k++) {
                oled_box(next,x+k,21+k,2,2);
                oled_box(next,x+k,26-k,2,2);
            }
        } else if (happy && !listening) {
            for (unsigned k=0;k<4;k++) {
                oled_box(next,x-1+k,25-k,2,3);
                oled_box(next,x+5-k,25-k,2,3);
            }
        } else {
            int gaze=phase%28<7?-2:phase%28<14?2:0;
            if (listening || busy) gaze=0;
            x=(unsigned)((int)x+gaze);
            oled_box(next,x,21,6,9);
            oled_box(next,x+1,20,4,11);
            next[2][x+1]&=~0xc0u;
            next[2][x+2]&=~0xc0u;
        }
        oled_box(next,side?36:11,33,4,2);
    }
    if (alert) {
        oled_box(next,22,35,7,2);
        oled_box(next,20,37,2,2);
        oled_box(next,29,37,2,2);
    } else if (listening || busy) {
        for (unsigned k=0;k<3;k++) {
            unsigned h=(phase%3==k)?7:3;
            oled_box(next,20+4*k,37-h/2,3,h);
        }
    } else {
        oled_box(next,21,37,9,2);
        oled_box(next,19,35,3,3);
        oled_box(next,29,35,3,3);
        if (happy) oled_box(next,22,39,7,2);
    }

    if (oled_rows[0]==OLED_AP) {
        unsigned x=6;
        for (const char *c="10.0.0.1"; *c; ++c) {
            if (*c=='.') {
                next[7][x]=next[7][x+1]=0x60;
                x+=3;
            } else {
                memcpy(&next[7][x],oled_digits[*c-'0'],5);
                x+=6;
            }
        }
    } else {
        unsigned sec=(utc+8u*3600u)%86400u;
        unsigned clock[]={sec/3600,sec/60%60,sec%60};
        for (unsigned k=0;k<3;k++) {
            unsigned x=3+16*k;
            if (utc) {
                memcpy(&next[7][x],oled_digits[clock[k]/10],5);
                memcpy(&next[7][x+6],oled_digits[clock[k]%10],5);
            } else {
                memset(&next[7][x],8,5);
                memset(&next[7][x+6],8,5);
            }
            if (k<2) next[7][x+13]=next[7][x+14]=0x36;
        }
    }
    for (unsigned p=0;p<8;p++) {
        unsigned a=0,b=52;
        if (!oled_redraw) {
            while (a<b && next[p][a]==oled_face[p][a]) a++;
            if (a==b) continue;
            while (next[p][b-1]==oled_face[p][b-1]) b--;
        }
        oled_span(p,a,&next[p][a],b-a);
        memcpy(&oled_face[p][a],&next[p][a],b-a);
    }
}

#ifdef MC_VOICE
static bool voice_caption(TickType_t now);
#endif

static void mc_oled_poll(bool sampling)
{
    static TickType_t last;
    if (!oled_probed) mc_oled_probe();
    TickType_t now=xTaskGetTickCount();
    if (!oled_redraw && sampling==(oled_rows[2]==OLED_MIC) &&
        now-last<pdMS_TO_TICKS(mc_eco && !sampling?1000:160)) return;
    last=now;
#ifdef MC_VTEST
    mc_supply_t panel;
    supply_snapshot(&panel);
    static uint32_t revision;
    static TickType_t changed;
    if (panel.rev!=revision) {
        revision=panel.rev;
        changed=now;
    }
#endif
    if (!oled_ready) return;
    const char *s=mc_network_status();
    uint8_t net=OLED_JOIN;
    if (!strcmp(s,"wifi=setup_starting")) net=OLED_PREP;
    else if (strstr(s,"wifi=setup ")) net=OLED_AP;
    else if (!strcmp(s,"wifi=waiting_for_network")) net=OLED_WAIT;
    else if (strstr(s,"failed") || strstr(s,"error") || strstr(s,"timeout") ||
             strstr(s,"link_lost") || strstr(s,"unexpected_mode")) net=OLED_ERR;
    else if (strstr(s,"wifi=ipv4_up")) net=OLED_NET;
    else if (strstr(s,"press_BTN2")) net=OLED_BUTTON;
#ifdef MC_VTEST
    bool display_set=panel.enabled || (net==OLED_NET && panel.source &&
        now-changed<pdMS_TO_TICKS(8000));
    if (display_set) {
        oled_setpoint(0,panel.mv);
        int mv=mc_cv_out_mv;
        if (panel.enabled && mv>=0) oled_setpoint(1,(uint16_t)mv);
        else oled_row(1,net);
    } else
#endif
    {
        oled_row(0,net);
        oled_row(1,mc_feishu_replying()?OLED_REPLY:mc_feishu_online()?OLED_UP:OLED_DOWN);
    }
#ifdef MC_VOICE
    if (!voice_caption(now))
#endif
        oled_row(2,sampling?OLED_MIC:OLED_MUTE);
#ifdef MC_VTEST
    if (panel.enabled) {
        if (oled_rows[3]!=0xfe || oled_redraw) {
            static const uint8_t on[76]={[5]=62,65,65,65,34,0,31,32,64,32,31,
                0,0,0,62,65,65,65,62,0,127,2,4,8,127};
            oled_span(6,52,on,sizeof on);
            oled_span(7,52,(uint8_t[76]){0},76);
            oled_rows[3]=0xfe;
        }
    } else
#endif
        oled_row(3,oled_outputs_off()?OLED_OFF:OLED_CHECK);
    oled_draw_face(mc_clock_utc(),mc_eco && !sampling?14:now/pdMS_TO_TICKS(160));
    if (oled_redraw) {
        oled_write(false,(const uint8_t[]){0xaf},1);
        oled_redraw=false;
        mc_write("[OLED] SPI first frame sent\r\n");
    }
}
