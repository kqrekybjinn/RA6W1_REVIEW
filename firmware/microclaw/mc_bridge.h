/* Local RTT only, no network call site and no persistent enable.
 * UART2 TX on the idle microphone clock pad supplies eight falling edges.
 * 1 Mbaud 8N1, 0xff: one start bit per 10 us. The finite FIFO drains even
 * when the CPU is halted. All four pads use GPIO-triggered hardware one-shots.
 * Scope and trip are isolated-EK fixtures and are excluded from MC_VTEST. */
#include "bridge_timing.h"
#include "fs_gate_test.h"

static TIMER_Type *const br_timer[] = {
    TIMER, (TIMER_Type *)TIMER2_BASE, (TIMER_Type *)TIMER3_BASE, (TIMER_Type *)TIMER4_BASE
};

#ifndef MC_VTEST
static void bridge_status(void)
{
    SEGGER_RTT_printf(0,"[BR] scope_only=1 live=locked idle=%u pads=%u adc=%u trip_pin=%u timer5=%u uart2=%u freeze=%u\r\n",
        oled_outputs_off(),(GPIO->P1_DATA_REG>>10)&15u,(RTC->LDO_ENABLE2_REG>>3)&15u,
        GPIO->P1_DATA_REG&1u,TIMER5->TIMER5_CTRL_REG,CRG_PER->CLK_COM_REG_b.UART2_ENABLE,
        GPREG->DEBUG_REG_b.SYS_CPU_FREEZE_EN);
}
#endif

static bool bridge_free(void)
{
    if (!oled_outputs_off() || (GPIO->P1_DATA_REG&0x7c00u) || (RTC->LDO_ENABLE2_REG&0x78u) ||
        GPIO->P1_14_MODE_REG!=0x6300 || CRG_PER->CLK_COM_REG_b.UART2_ENABLE ||
        NVIC_GetEnableIRQ(UART2_IRQn) || NVIC_GetEnableIRQ(CAPTIMER_IRQn) ||
        NVIC_GetPendingIRQ(CAPTIMER_IRQn) || TIMER5->TIMER5_GPIO3_CONF_REG ||
        TIMER5->TIMER5_GPIO4_CONF_REG || TIMER5->TIMER5_PWM_SYNC_REG || TIMER->TIMER_PWM_SYNC_REG)
        return false;
    for (unsigned i=0;i<5;i++) {
        TIMER_Type *t=(TIMER_Type *)(TIMER_BASE+256*i);
        if (t->TIMER_CTRL_REG || t->TIMER_SETTINGS_REG || t->TIMER_SHOTWIDTH_REG ||
            t->TIMER_PRE_SETTINGS_REG || t->TIMER_GPIO1_CONF_REG || t->TIMER_GPIO2_CONF_REG ||
            t->TIMER_PWM_CTRL_REG || NVIC_GetEnableIRQ((IRQn_Type)(TIMER_IRQn+i))) return false;
    }
    for (unsigned i=0;i<32;i++) {
        unsigned pid=R32(GPIO_BASE+0x24+4*i)&127;
        if (pid==GPIO_W_PERIPHERAL_UART2_TX || (pid>=46 && pid<=49)) return false;
    }
    return true;
}

/* The first LP -> DIVN synchronization is much longer than a PWM tick. */
static bool bridge_ready(TIMER_Type *t)
{
    unsigned start=ra_cycles();
    for (unsigned i=0;i<8192 && ra_cycles()-start<SystemCoreClock/1000u;i++)
        if ((t->TIMER_STATUS_REG&0xa00u)==0x800u) return true;
    SEGGER_RTT_printf(0,"[BR] timer=%u sync timeout status=%x\r\n",
        1u+((uintptr_t)t-TIMER_BASE)/256u,t->TIMER_STATUS_REG);
    return false;
}

__STATIC_FORCEINLINE void bridge_disconnect(void)
{
    GPIO->P1_RESET_DATA_REG=15u<<10;
    GPIO->P1_10_MODE_REG=0x2300;
    GPIO->P1_11_MODE_REG=0x2300;
    GPIO->P1_12_MODE_REG=0x2300;
    GPIO->P1_13_MODE_REG=0x2300;
    __DSB();
}

/* Both the isolated scope test and closed loop load new widths in the
 * gap between packets. The trigger UART stays off until all four match. */
BSP_PLACE_IN_SECTION(BSP_SECTION_CODE_IN_RAM)
static bool bridge_load_widths(const bridge_pulse_t p[4])
{
    if (UART2->UART2_FR_REG_b.BUSY || (GPIO->P1_DATA_REG&0x3c00u)) return false;
    for (unsigned i=0;i<4;i++)
        if (br_timer[i]->TIMER_STATUS_REG&0x20cu) return false;
    UART2->UART2_CR_REG=0x100;
    for (unsigned i=0;i<4;i+=2) {
        br_timer[i]->TIMER_SHOTWIDTH_REG=p[i].width-1;
        br_timer[i+1]->TIMER_SETTINGS_REG=p[i+1].delay-5;
    }
    unsigned start=ra_cycles();
    for (unsigned poll=0;(br_timer[1]->TIMER_STATUS_REG|br_timer[3]->TIMER_STATUS_REG)&0x200u;poll++)
        if (poll>=256 || ra_cycles()-start>SystemCoreClock/200000u) return false;
    br_timer[1]->TIMER_SHOTWIDTH_REG=p[1].width-1;
    br_timer[3]->TIMER_SHOTWIDTH_REG=p[3].width-1;
    return true;
}

#ifndef MC_VTEST
/* The original scope test uses a 2.425 us input pulse. A flash line fill between
 * observing the edge and disconnecting the pads can consume that window. */
BSP_PLACE_IN_SECTION(BSP_SECTION_CODE_IN_RAM)
static bool bridge_packet(const bridge_pulse_t pulse[4], unsigned a, unsigned b, bool trip)
{
    volatile uint32_t *const cap[]={&TIMER5->TIMER5_CAPTURE_GPIO1_REG,&TIMER5->TIMER5_CAPTURE_GPIO2_REG,
                                    &TIMER5->TIMER5_CAPTURE_GPIO3_REG,&TIMER5->TIMER5_CAPTURE_GPIO4_REG};
    uint32_t edge[4][BR_FRAMES], last[4];
    unsigned count[4]={0}, extra=0;
    TIMER5->TIMER5_GPIO1_CONF_REG=TIMER5->TIMER5_GPIO2_CONF_REG=25+a;
    TIMER5->TIMER5_GPIO3_CONF_REG=TIMER5->TIMER5_GPIO4_CONF_REG=25+b;
    TIMER5->TIMER5_CTRL_REG=0x5d1; /* IN1/3 rising, IN2/4 falling */
    R_BSP_SoftwareDelay(2,BSP_DELAY_UNITS_MICROSECONDS);
    for (unsigned k=0;k<4;k++) last[k]=*cap[k];

    /* Queue the complete packet with TX stopped. No software timing loop
     * creates an edge, and there is no DMA reload or background feeder. */
    UART2->UART2_CR_REG=0x100;
    for (unsigned n=0;n<BR_FRAMES;n++) {
        if (UART2->UART2_FR_REG_b.TXFF) {
            mc_write("[BR] trigger FIFO full\r\n");
            return false;
        }
        *(volatile uint8_t *)&UART2->UART2_DR_REG=0xff;
    }
    /* TIMER5 retains one timestamp per edge type. During the isolated
     * capture only, defer RTOS-level IRQs for one 80 us packet (100 us
     * timeout). Leave the software trip test fully interruptible. */
    unsigned limit=SystemCoreClock/10000u;
    if (!trip) taskENTER_CRITICAL();
    unsigned start=ra_cycles();
    UART2->UART2_CR_REG=0x101;
    if (trip) {
        /* Abort on a real high level, leaving more triggers in the FIFO. */
        unsigned levels;
        do {
            levels=GPIO->P1_DATA_REG;
        } while (!(levels&(1u<<10)) && ra_cycles()-start<limit);
        unsigned begin=ra_cycles();
        bridge_disconnect();
        unsigned cycles=ra_cycles()-begin;
        bool active=(levels&0x1400u)==0x1400u;
        R_BSP_SoftwareDelay(2,BSP_DELAY_UNITS_MICROSECONDS);
        for (unsigned k=0;k<4;k++) last[k]=*cap[k];
        bool pending=UART2->UART2_FR_REG_b.BUSY;
        while (UART2->UART2_FR_REG_b.BUSY && ra_cycles()-start<limit) {}
        R_BSP_SoftwareDelay(15,BSP_DELAY_UNITS_MICROSECONDS);
        for (unsigned k=0;k<4;k++) extra+=*cap[k]!=last[k];
        bool quiet=!(GPIO->P1_DATA_REG&0x3c00u) && !UART2->UART2_FR_REG_b.BUSY && !extra;
        unsigned f=last[1]-last[0],e=last[3]-last[2];
        SEGGER_RTT_printf(0,"[BR] sw_trip active=%u pending=%u cycles=%u widths=%u,%u extra=%u quiet=%u\r\n",
            active,pending,cycles,f,e,extra,quiet);
        return active && pending && quiet && f && e && f<pulse[0].width-1 && e<pulse[2].width-1;
    }
    do {
        for (unsigned k=0;k<4;k++) {
            unsigned v=*cap[k];
            if (v==last[k]) continue;
            last[k]=v;
            if (count[k]<BR_FRAMES) edge[k][count[k]++]=v;
            else extra++;
        }
    } while (ra_cycles()-start<limit &&
             (UART2->UART2_FR_REG_b.BUSY || count[3]<BR_FRAMES));
    taskEXIT_CRITICAL();
    R_BSP_SoftwareDelay(12,BSP_DELAY_UNITS_MICROSECONDS);
    for (unsigned k=0;k<4;k++) extra+=*cap[k]!=last[k];
    TIMER5->TIMER5_CTRL_REG=0x5d0;
    if (extra || (GPIO->P1_DATA_REG&0x3c00u) || UART2->UART2_FR_REG_b.BUSY ||
        count[0]!=BR_FRAMES || count[1]!=BR_FRAMES || count[2]!=BR_FRAMES || count[3]!=BR_FRAMES) {
        SEGGER_RTT_printf(0,"[BR] incomplete pair=%u,%u n=%u,%u,%u,%u extra=%u pads=%u\r\n",
            a,b,count[0],count[1],count[2],count[3],extra,(GPIO->P1_DATA_REG>>10)&15u);
        return false;
    }
    bool sync=b==2;
    bridge_check_t r=bridge_check(edge,pulse[a].width,pulse[b].width,sync);
    SEGGER_RTT_printf(0,"[BR] J203=%u,%u n=%u period=%u..%u first_width=%u,%u gap=%u..%u skew=%u bad=%u\r\n",
        9+2*a,9+2*b,BR_FRAMES,r.period_min,r.period_max,edge[1][0]-edge[0][0],edge[3][0]-edge[2][0],
        sync?0:r.gap_min,r.gap_max,r.skew_max,r.bad);
    return !r.bad;
}

#endif

typedef struct {
    unsigned frozen,cpu_freeze,cr,integer,frac,line,wa;
} bridge_session_t;

static void bridge_close(const bridge_session_t *s);

/* Start the clocks with the four pads still disconnected. */
static bool bridge_open(bridge_session_t *s, const bridge_pulse_t p[4])
{
    if (!bridge_free() || R_FSP_SystemClockHzGet(FSP_PRIV_CLOCK_UART)!=80000000u) {
        mc_write("[BR] refused busy or clock\r\n");
        return false;
    }
    CRG_PER->SET_CLK_COM_REG=CRG_PER_SET_CLK_COM_REG_UART2_ENABLE_Msk;
    *s=(bridge_session_t){CRG_TOP->SET_FREEZE_REG&0x3eu,GPREG->DEBUG_REG_b.SYS_CPU_FREEZE_EN,
        UART2->UART2_CR_REG,UART2->UART2_IBRD_REG,UART2->UART2_FBRD_REG,
        UART2->UART2_LCR_H_REG,UART2->UART2_WA_REG};
    if ((s->cr&1) || UART2->UART2_IMSC_REG || UART2->UART2_DMACR_REG || UART2->UART2_FR_REG_b.BUSY) {
        mc_write("[BR] UART2 busy\r\n");
        CRG_PER->RESET_CLK_COM_REG=CRG_PER_RESET_CLK_COM_REG_UART2_ENABLE_Msk;
        return false;
    }
    CRG_TOP->RESET_FREEZE_REG=s->frozen;
    UART2->UART2_CR_REG=0;
    UART2->UART2_IBRD_REG=5;
    UART2->UART2_FBRD_REG=0;
    UART2->UART2_WA_REG=0;
    UART2->UART2_LCR_H_REG=0x70; /* 8N1, FIFO */
    UART2->UART2_CR_REG=0x100;
    GPIO->P1_14_MODE_REG=0x2300|GPIO_W_PERIPHERAL_UART2_TX;
    TIMER5->TIMER5_CTRL_REG=0x80;
    TIMER5->TIMER5_CTRL_REG=0x5d0;
    for (unsigned i=0;i<4;i++) {
        TIMER_Type *t=br_timer[i];
        t->TIMER_CTRL_REG=0x80;
        t->TIMER_CTRL_REG=0x18a; /* DIVN, one-shot, GPIO1 falling edge */
    }
    if (!bridge_ready((TIMER_Type *)TIMER5_BASE)) goto stop;
    TIMER5->TIMER5_SETTINGS_REG=UINT32_MAX;
    for (unsigned i=0;i<4;i++) {
        TIMER_Type *t=br_timer[i];
        if (!bridge_ready(t)) goto stop;
        t->TIMER_GPIO1_CONF_REG=29; /* P1_14, J203-17 */
        t->TIMER_SETTINGS_REG=p[i].delay-5; /* pad to pad sync at 40 MHz */
        if (!bridge_ready(t)) goto stop;
        t->TIMER_SHOTWIDTH_REG=p[i].width-1;
    }
    if (!bridge_ready((TIMER_Type *)TIMER5_BASE) || !(GPIO->P1_DATA_REG&(1u<<14)) ||
        R_FSP_SystemClockHzGet(FSP_PRIV_CLOCK_TIMER5)!=40000000u) {
        mc_write("[BR] reference not idle or capture clock invalid\r\n");
        goto stop;
    }
    /* RESET_FREEZE alone does not release the timers at a debugger halt.
     * Let the finite packet finish, then restore the retained system bit
     * only after all four outputs have been physically disconnected. */
    GPREG->DEBUG_REG_b.SYS_CPU_FREEZE_EN=0;
    __DSB();
    if (GPREG->DEBUG_REG_b.SYS_CPU_FREEZE_EN || (CRG_TOP->SET_FREEZE_REG&0x3eu)) {
        mc_write("[BR] refused debug freeze\r\n");
        goto stop;
    }
    for (unsigned i=0;i<4;i++) {
        if (!bridge_ready(br_timer[i]) ||
            R_FSP_SystemClockHzGet(FSP_PRIV_CLOCK_TIMER+i)!=40000000u) {
            mc_write("[BR] pulse clock invalid\r\n");
            goto stop;
        }
        br_timer[i]->TIMER_CTRL_REG=0x18b;
    }
    return true;
stop:
    bridge_close(s);
    return false;
}

static bool bridge_route(void)
{
    for (unsigned i=0;i<4;i++)
        R32(GPIO_BASE+0x84+4*i)=0x2300u|(GPIO_W_PERIPHERAL_TIM_1SHOT+i);
    R_BSP_SoftwareDelay(12,BSP_DELAY_UNITS_MICROSECONDS);
    if (GPIO->P1_DATA_REG&0x3c00u) {
        bridge_disconnect();
        mc_write("[BR] unexpected high before trigger\r\n");
        return false;
    }
    return true;
}

static void bridge_close(const bridge_session_t *s)
{
    bridge_disconnect();
    GPREG->DEBUG_REG_b.SYS_CPU_FREEZE_EN=s->cpu_freeze&1u;
    for (unsigned i=0;i<5;i++) {
        TIMER_Type *t=(TIMER_Type *)(TIMER_BASE+256*i);
        t->TIMER_CTRL_REG=0x180;
        t->TIMER_GPIO1_CONF_REG=t->TIMER_GPIO2_CONF_REG=0;
        t->TIMER_SETTINGS_REG=0;
        R_BSP_SoftwareDelay(1,BSP_DELAY_UNITS_MICROSECONDS);
        t->TIMER_SHOTWIDTH_REG=0;
        t->TIMER_CLEAR_IRQ_REG=1;
        R_BSP_SoftwareDelay(1,BSP_DELAY_UNITS_MICROSECONDS);
        t->TIMER_CTRL_REG=0;
    }
    TIMER5->TIMER5_GPIO3_CONF_REG=TIMER5->TIMER5_GPIO4_CONF_REG=0;
    TIMER5->TIMER5_CLEAR_GPIO_EVENT_REG=15;
    TIMER->TIMER_CLEAR_GPIO_EVENT_REG=15;
    for (unsigned i=0;i<4;i++) R32(GPIO_BASE+0x84+4*i)=0x2200;
    GPIO->P1_14_MODE_REG=0x6300;
    UART2->UART2_CR_REG=0;
    UART2->UART2_LCR_H_REG=0;
    UART2->UART2_IBRD_REG=s->integer;
    UART2->UART2_FBRD_REG=s->frac;
    UART2->UART2_WA_REG=s->wa;
    UART2->UART2_LCR_H_REG=s->line;
    UART2->UART2_CR_REG=s->cr;
    CRG_PER->RESET_CLK_COM_REG=CRG_PER_RESET_CLK_COM_REG_UART2_ENABLE_Msk;
    CRG_TOP->SET_FREEZE_REG=s->frozen;
}

#ifndef MC_VTEST
static bool bridge_scope(unsigned target_mv, bool trip)
{
    fs_control_config_t cfg;
    fs_control_config_default(&cfg);
    fs_control_output_t cmd={0};
    bridge_pulse_t p[4];
    fs_control_modulate(&cfg,target_mv/12000.0f,&cmd);
    if (target_mv==3000) bridge_limit_pair(&cmd,FS_GATE_TEST_VLEFT_MAX_LOW);
    if (!bridge_timing(&cmd,p)) {
        mc_write("[BR] invalid pulse plan\r\n");
        return false;
    }
    SEGGER_RTT_printf(0,"[BR] %s nominal_mv=12000/%u F1/F2=%u/%u E1/E2=%u/%u period=%u\r\n",
        fs_control_mode_name(cmd.mode),target_mv,p[0].width,p[1].width,p[2].width,p[3].width,BR_PERIOD);
    bridge_session_t s;
    bridge_pulse_t initial[4];
    fs_control_output_t start={.left_leg_command=0.05f,.right_leg_command=FS_GATE_TEST_RIGHT_HIGH};
    if (!bridge_timing(&start,initial) || !bridge_open(&s,initial)) return false;
    bool ok=bridge_route() && bridge_load_widths(p) && bridge_packet(p,0,trip?2:1,trip);
    if (ok && !trip) ok=bridge_packet(p,2,3,false) && bridge_packet(p,0,2,false);
    bridge_close(&s);
    SEGGER_RTT_printf(0,"[BR] %s pass=%u idle=%u pads=%u live=locked\r\n",
        trip?"trip":"scope",ok,oled_outputs_off(),(GPIO->P1_DATA_REG>>10)&15u);
    return ok;
}
#endif
