/* Local, on-demand INMP441 input. No audio is stored or sent over the network.
 * J203-17 SCK, J203-19 WS, J201-22 SD. L/R = GND selects the left slot. */
#include "r_gpio_w.h"

/* Read the local pad clocks without a microphone attached. Use minimum
 * intervals because preemption can skip transitions between two reads. */
static void mc_mic_clocks(void)
{
    if (TIMER5->TIMER5_CTRL_REG || TIMER5->TIMER5_SETTINGS_REG || TIMER5->TIMER5_PWM_CTRL_REG ||
        TIMER5->TIMER5_GPIO1_CONF_REG || TIMER5->TIMER5_GPIO2_CONF_REG ||
        TIMER5->TIMER5_PRE_SETTINGS_REG || NVIC_GetEnableIRQ(CAPTIMER_IRQn)) {
        mc_write("[MIC] clock capture busy\r\n");
        return;
    }
    unsigned frozen=CRG_TOP->SET_FREEZE_REG & 32u;
    CRG_TOP->RESET_FREEZE_REG=frozen;
    TIMER5->TIMER5_CTRL_REG=0x80;
    TIMER5->TIMER5_CTRL_REG=0x1c0;
    TIMER5->TIMER5_SETTINGS_REG=UINT32_MAX;
    TIMER5->TIMER5_GPIO1_CONF_REG=29;
    TIMER5->TIMER5_GPIO2_CONF_REG=30;
    R_BSP_SoftwareDelay(2,BSP_DELAY_UNITS_MICROSECONDS);
    TIMER5->TIMER5_CTRL_REG=0x1c1;
    unsigned first[2]={0}, last[2]={0}, n[2]={0}, shortest[2]={UINT32_MAX,UINT32_MAX};
    TickType_t start=xTaskGetTickCount();
    while (xTaskGetTickCount()-start<pdMS_TO_TICKS(4)) {
        unsigned v[]={TIMER5->TIMER5_CAPTURE_GPIO1_REG,TIMER5->TIMER5_CAPTURE_GPIO2_REG};
        for (unsigned k=0; k<2; ++k) {
            if (v[k]==last[k]) continue;
            if (n[k]==1) first[k]=v[k];
            if (n[k]>1 && v[k]-last[k]<shortest[k]) shortest[k]=v[k]-last[k];
            last[k]=v[k];
            n[k]++;
        }
    }
    TIMER5->TIMER5_CTRL_REG=0x1c0;
    TIMER5->TIMER5_GPIO1_CONF_REG=0;
    TIMER5->TIMER5_GPIO2_CONF_REG=0;
    TIMER5->TIMER5_CLEAR_GPIO_EVENT_REG=3;
    TIMER5->TIMER5_SETTINGS_REG=0;
    TIMER5->TIMER5_CTRL_REG=0;
    CRG_TOP->SET_FREEZE_REG=frozen;
    for (unsigned k=0; k<2; k++)
        SEGGER_RTT_printf(0,"[MIC] %s edges=%u min_ticks=%u span=%u\r\n",k?"WS":"BCLK",n[k],
                          n[k]>2?shortest[k]:0,n[k]>2?last[k]-first[k]:0);
}

/* Poll the DAI request without installing an ISR or masking Wi-Fi interrupts.
 * The second slot is drained even though only the left-channel PCM16 is kept. */
static unsigned mc_mic_frame(int16_t pcm16[320])
{
    unsigned n = 0;
    TickType_t start = xTaskGetTickCount();
    NVIC_ClearPendingIRQ(DAI_RX_IRQn);
    while (n < 320 && xTaskGetTickCount() - start < pdMS_TO_TICKS(40)) {
        if (!NVIC_GetPendingIRQ(DAI_RX_IRQn)) continue;
        NVIC_ClearPendingIRQ(DAI_RX_IRQn);
        pcm16[n++] = (int16_t)(DAI->DAI_RX1_REG >> 16);
        (void)DAI->DAI_RX2_REG;
    }
    return n;
}

#ifdef MC_VOICE
static bool voice_session;
static void voice_capture(void);
#endif

static bool mc_mic_probe(void)
{
    bool started=false;
    const unsigned sd = GPIO->P0_10_MODE_REG;
    const unsigned sck = GPIO->P1_14_MODE_REG;
    const unsigned ws = GPIO->P1_15_MODE_REG;
    if (sd != 0x2200 || sck != 0x6300 || ws != 0x2200) {
        mc_write("[MIC] pins busy\r\n");
        return false;
    }
    if (NVIC_GetEnableIRQ(DAI_RX_IRQn) || NVIC_GetEnableIRQ(DAI_TX_IRQn) ||
        FPLL->PLLD_CTRL_REG_b.FPLL_EN) {
        mc_write("[MIC] audio clock or IRQ busy\r\n");
        return false;
    }

    /* RAFW 2.2.1 hw_clk_enable_fpll(FPLL_98M,FPLL_MODE_NO_IRM), with a timeout.
     * Leave the shared system oscillator and PLL1 supply under BSP control. */
    if (!RTC->LDO_ENABLE_REG_b.LDO_EN_LDO_PLL1 || !CRG_COM->XTAL40M_CTRL_REG_b.XTAL40M_EN) {
        mc_write("[MIC] XTAL40M or PLL supply unavailable\r\n");
        return false;
    }
    const unsigned xtal = CRG_COM->XTAL40M_CTRL_REG_b.XTAL40M_FPLL_EN;
    const unsigned pll = FPLL->PLLD_CTRL_REG;
    const unsigned cfg = FPLL->PLLD_CONFIG_REG;
    const unsigned fbdiv = FPLL->PLLD_FBDIV_REG;
    const unsigned mask = FPLL->PLLD_IRQ_MASK_REG;
    CRG_COM->XTAL40M_CTRL_REG_b.XTAL40M_FPLL_EN = 1;
    FPLL->PLLD_IRQ_MASK_REG = 3;
    FPLL->PLLD_CONFIG_REG_b.INDIV = 5;
    FPLL->PLLD_CONFIG_REG_b.OUTDIV = 3;
    FPLL->PLLD_CONFIG_REG_b.BIAS_HOLD = 0;
    FPLL->PLLD_FBDIV_REG_b.FBDIV = (0x27u << 13) | 0xa4au;
    FPLL->PLLD_CTRL_REG_b.VCO_EN = 1;
    FPLL->PLLD_CTRL_REG_b.FPLL_EN = 1;
    FPLL->PLLD_CTRL_REG_b.PFD_CP_EN = 1;
    FPLL->PLLD_CTRL_REG_b.CLKOUT_EN = 1;
    /* Debug trace can stop after detaching a probe. Timeouts must still run. */
    TickType_t pll_start = xTaskGetTickCount();
    while (!FPLL->PLLD_STATUS_REG_b.STA_PLL_LOCK) {
        if (xTaskGetTickCount() - pll_start > pdMS_TO_TICKS(10)) {
            mc_write("[MIC] FPLL timeout\r\n");
            goto restore_pll;
        }
    }

    const unsigned aud = CRG_APU->APU_AUD_CLK_REG;
    if (CRG_APU->APU_AUD_CLK_REG_b.AUD_CLK_EN) {
        mc_write("[MIC] APU busy\r\n");
        goto restore_pll;
    }
    CRG_APU->APU_AUD_CLK_REG_b.AUD_PCLK_DIV = 1;
    CRG_APU->APU_AUD_CLK_REG_b.AUD_CLK_DIV = 1;
    CRG_APU->APU_AUD_CLK_REG_b.AUD_CLK_EN = 1;
    const unsigned pcm = APU_DSP->APU_PCM_CLK_REG;
    const unsigned div = APU_DSP->APU_PCM1_DIV_REG;
    const unsigned fifo = SRC_IF->APU_DAI_FIFO_CTRL_REG;
    const unsigned ctrl = APU_DSP->APU_CTRL_REG;
    const unsigned en = DAI->DAI_ENABLE_REG;
    volatile uint32_t *const regs[] = {
        &DAI->DAI_MODE_REG, &DAI->DAI_SLOT_CNT_REG, &DAI->DAI_CONFIG_REG,
        &DAI->DAI_W_LEN_REG, &DAI->DAI_DATA_OUT_CTRL_REG, &DAI->DAI_OFFSET_MSB_REG,
        &DAI->DAI_OFFSET_LSB_REG, &DAI->DAI_RX1_CH_REG, &DAI->DAI_RX2_CH_REG,
        &DAI->DAI_SR_CONFIG_REG
    };
    unsigned saved[sizeof regs / sizeof regs[0]];
    for (unsigned k=0; k<sizeof saved / sizeof saved[0]; k++) saved[k]=*regs[k];
    DAI->DAI_ENABLE_REG = 0;
    APU_DSP->APU_PCM1_DIV_REG_b.PCM1_DIV = 1;
    APU_DSP->APU_PCM_CLK_REG_b.PCM1_CLK_EN = 1;
    SRC_IF->APU_DAI_FIFO_CTRL_REG = 0;
    DAI->DAI_MODE_REG = 1;             /* Master. */
    DAI->DAI_SLOT_CNT_REG = 2;
    DAI->DAI_CONFIG_REG = 1u << 2;    /* I2S, 64 BCLKs per frame. */
    DAI->DAI_W_LEN_REG = 2;            /* 24 valid bits per slot. */
    DAI->DAI_DATA_OUT_CTRL_REG = 0;    /* Sample rising, left on WS low, no TX. */
    DAI->DAI_OFFSET_MSB_REG = 0;
    DAI->DAI_OFFSET_LSB_REG = 0;
    DAI->DAI_RX1_CH_REG = 1;
    DAI->DAI_RX2_CH_REG = 2;
    DAI->DAI_SR_CONFIG_REG = 5;        /* 16 kHz. */
    GPIO->P0_10_MODE_REG = 0x2200u | GPIO_W_PERIPHERAL_PCM_DI;
    GPIO->P1_15_MODE_REG = 0x2300u | GPIO_W_PERIPHERAL_PCM_FSC;
    GPIO->P1_14_MODE_REG = 0x2300u | GPIO_W_PERIPHERAL_PCM_CLK;
    APU_DSP->APU_CTRL_REG_b.DAI1_EN = 1;
    DAI->DAI_ENABLE_REG = 1;
    started=true;
#ifdef MC_VOICE
    if (!voice_session)
#endif
        mc_mic_clocks();
    mc_oled_poll(true);
    /* Power-on mute lasts 2^18 SCK cycles (256 ms at 1.024 MHz). */
    vTaskDelay(pdMS_TO_TICKS(300));
#ifdef MC_VOICE
    if (voice_session) {
        voice_capture();
        goto restore_dai;
    }
#endif
    int16_t pcm16[320];
    for (unsigned i=0; i<5; i++) {
        unsigned start = ra_cycles();
        unsigned n = mc_mic_frame(pcm16);
        unsigned cycles = ra_cycles() - start;
        if (n != 320) {
            SEGGER_RTT_printf(0,"[MIC] RX timeout n=%u\r\n",n);
            break;
        }
        int lo=pcm16[0], hi=pcm16[0];
        for (unsigned j=1; j<n; j++) {
            if (pcm16[j]<lo) lo=pcm16[j];
            if (pcm16[j]>hi) hi=pcm16[j];
        }
        SEGGER_RTT_printf(0,"[MIC] frame=%u n=%u cycles=%u p2p=%u\r\n",i+1,n,cycles,(unsigned)(hi-lo));
        if (i<4) {
            vTaskDelay(pdMS_TO_TICKS(180));
            mc_oled_poll(true);
        }
    }
#ifdef MC_VOICE
restore_dai:
#endif
    DAI->DAI_ENABLE_REG = 0;
    GPIO->P1_14_MODE_REG = sck;
    GPIO->P1_15_MODE_REG = ws;
    GPIO->P0_10_MODE_REG = sd;
    for (unsigned k=0; k<sizeof saved / sizeof saved[0]; k++) *regs[k]=saved[k];
    APU_DSP->APU_CTRL_REG = ctrl;
    DAI->DAI_ENABLE_REG = en;
    SRC_IF->APU_DAI_FIFO_CTRL_REG = fifo;
    APU_DSP->APU_PCM_CLK_REG = pcm;
    APU_DSP->APU_PCM1_DIV_REG = div;
    CRG_APU->APU_AUD_CLK_REG = aud;
    NVIC_ClearPendingIRQ(DAI_RX_IRQn);
    NVIC_ClearPendingIRQ(DAI_TX_IRQn);
    mc_oled_poll(false);
restore_pll:
    FPLL->PLLD_CTRL_REG = pll;
    FPLL->PLLD_CONFIG_REG = cfg;
    FPLL->PLLD_FBDIV_REG = fbdiv;
    FPLL->PLLD_IRQ_CLR_REG = 3;
    FPLL->PLLD_IRQ_MASK_REG = mask;
    CRG_COM->XTAL40M_CTRL_REG_b.XTAL40M_FPLL_EN = xtal & 1u;
    mc_write("[MIC] stopped\r\n");
    return started;
}
