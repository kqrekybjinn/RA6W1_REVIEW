/* Local RTT only. No pin writes, no gate driver. FSP W 2.2.1 register layout. */
#include "bsp_api.h"

static void bench_timers(void)
{
    TIMER_Type *const t[] = {TIMER,(TIMER_Type *)TIMER2_BASE,
        (TIMER_Type *)TIMER3_BASE,(TIMER_Type *)TIMER4_BASE};
    for (unsigned i=0;i<30;i++) {
        unsigned pid=R32(GPIO_BASE+0x24+4*i)&127;
        if (pid>=38 && pid<=41) {
            mc_write("[P1] PWM routed, refused\r\n");
            return;
        }
    }
    uint32_t ctrl[4],pre[4],reload[4],before[4],delta[4];
    for (unsigned i=0;i<4;i++) {
        ctrl[i]=t[i]->TIMER_CTRL_REG;
        if ((ctrl[i]&0x101) || t[i]->TIMER_PWM_CTRL_REG || t[i]->TIMER_PWM_SYNC_REG) {
            SEGGER_RTT_printf(0,"[P1] busy timer=%u ctrl=%x\r\n",i+1,ctrl[i]);
            return;
        }
        pre[i]=t[i]->TIMER_PRE_SETTINGS_REG;
        reload[i]=t[i]->TIMER_SETTINGS_REG;
    }
    uint32_t frozen=CRG_TOP->SET_FREEZE_REG & 0x1e;
    CRG_TOP->RESET_FREEZE_REG=frozen;
    for (unsigned i=0;i<4;i++) {
        t[i]->TIMER_CTRL_REG=0x1c0;
        t[i]->TIMER_PRE_SETTINGS_REG=0;
        t[i]->TIMER_SETTINGS_REG=0xffffff;
    }
    unsigned hz=R_FSP_SystemClockHzGet(FSP_PRIV_CLOCK_TIMER);
    unsigned period=hz/100000;
    if (!period || hz%100000) {
        SEGGER_RTT_printf(0,"[P1] unsupported clock=%u\r\n",hz);
        goto restore;
    }
    unsigned pwm=(period-1)|((period/4)<<16);
    TIMER->TIMER_PWM_SYNC_REG=0x3e;
    for (unsigned i=0;i<4;i++) {
        t[i]->TIMER_PWM_CTRL_REG=pwm;
        t[i]->TIMER_CTRL_REG=0x1c1;
    }
    TIMER->TIMER_PWM_SYNC_REG=0x3f;
    uint32_t start=ra_cycles();
    for (unsigned i=0;i<4;i++) before[i]=t[i]->TIMER_TIMER_VAL_REG;
    R_BSP_SoftwareDelay(1000,BSP_DELAY_UNITS_MICROSECONDS);
    uint32_t cycles=ra_cycles()-start;
    unsigned match=0;
    for (unsigned i=0;i<4;i++) {
        delta[i]=(t[i]->TIMER_TIMER_VAL_REG-before[i])&0xffffff;
        if (t[i]->TIMER_PWM_CTRL_REG==pwm && !t[i]->TIMER_STATUS_REG_b.TIM_PWM_BUSY)
            match|=1u<<i;
    }
    /* Simulated software trip. Stop only the four internal counters. */
    start=ra_cycles();
    TIMER->TIMER_PWM_SYNC_REG=0;
    for (unsigned i=0;i<4;i++) {
        t[i]->TIMER_PWM_CTRL_REG=0;
        t[i]->TIMER_CTRL_REG=0x1c0;
    }
    __DSB();
    unsigned stop=ra_cycles()-start;
    R_BSP_SoftwareDelay(10,BSP_DELAY_UNITS_MICROSECONDS);
    for (unsigned i=0;i<4;i++) before[i]=t[i]->TIMER_TIMER_VAL_REG;
    R_BSP_SoftwareDelay(1000,BSP_DELAY_UNITS_MICROSECONDS);
    unsigned off=0;
    for (unsigned i=0;i<4;i++)
        if (before[i]==t[i]->TIMER_TIMER_VAL_REG && !(t[i]->TIMER_CTRL_REG&1)
            && !t[i]->TIMER_PWM_CTRL_REG) off|=1u<<i;
    SEGGER_RTT_printf(0,"[P1] core=%u timer=%u period=%u dc=%u match=%x\r\n",
        SystemCoreClock,hz,period,period/4,match);
    SEGGER_RTT_printf(0,"[P1] cycles=%u ticks=%u,%u,%u,%u stop_cycles=%u off=%x\r\n",
        cycles,delta[0],delta[1],delta[2],delta[3],stop,off);
restore:
    for (unsigned i=0;i<4;i++) {
        t[i]->TIMER_PRE_SETTINGS_REG=pre[i];
        t[i]->TIMER_SETTINGS_REG=reload[i];
        t[i]->TIMER_CTRL_REG=ctrl[i];
    }
    CRG_TOP->SET_FREEZE_REG=frozen;
}

/* Dedicated one-shot test on the four unused channels of the network build.
 * One 32-bit FIFO port per channel. No CPU sample reads while DMA runs. */
static void adc_dma_capture(void)
{
    enum { N=128 };
    static volatile uint32_t data[4][N+1];
    if (!CRG_TOP->CLK_AMBA_REG_b.GEN_DMA_ENABLE ||
        ((DMA->DMA_INT_STATUS_REG|DMA->DMA_INT_MASK_REG)&0xf000)) {
        mc_write("[DMA] unavailable clock/interrupt\r\n");
        return;
    }
    for (unsigned i=0;i<4;i++) {
        if (R32(DMA_BASE+0x190+i*32)&1) {
            mc_write("[DMA] channel busy\r\n");
            return;
        }
    }
    unsigned saved[4][5], mux=DMA->DMA_REQ_MUX4_REG;
    DMA->DMA_REQ_MUX4_REG=0x11100f0e;
    for (unsigned i=0;i<4;i++) {
        uintptr_t base=DMA_BASE+0x180+i*32;
        for (unsigned k=0;k<5;k++) saved[i][k]=R32(base+k*4);
        for (unsigned k=0;k<=N;k++) data[i][k]=UINT32_MAX;
        R32(base)=AUXADC_BASE+0x20+i*4;
        R32(base+4)=(uintptr_t)data[i];
        R32(base+8)=N-1;
        R32(base+12)=N-1;
        R32(base+16)=DMA_DMA0_CTRL_REG_BINC_Msk | DMA_DMA0_CTRL_REG_DREQ_MODE_Msk |
            (2u<<DMA_DMA0_CTRL_REG_BW_Pos) | (1u<<DMA_DMA0_CTRL_REG_BURST_MODE_Pos) |
            DMA_DMA0_CTRL_REG_BUS_ERROR_DETECT_Msk | DMA_DMA0_CTRL_REG_DMA_ON_Msk;
    }
    __DSB();
    AUXADC->XADC12B_DMA_EN_REG=15;
    uint32_t start=ra_cycles(), active=0, polls=0;
    AUXADC->SWITCHING_MODE_REG=0x1f0;
    do {
        vTaskDelay(1);
        active=0;
        for (unsigned i=0;i<4;i++) active|=(R32(DMA_BASE+0x190+i*32)&1)<<i;
    } while (++polls<12 && active);
    unsigned elapsed=ra_cycles()-start;
    AUXADC->SWITCHING_MODE_REG=0;
    AUXADC->XADC12B_DMA_EN_REG=0;
    unsigned good=0, filled[4]={0}, changes[4]={0};
    for (unsigned i=0;i<4;i++) {
        uintptr_t base=DMA_BASE+0x180+i*32;
        R32(base+16)&=~1u;
        unsigned wait=1000;
        while ((R32(base+16)&1) && wait) wait--;
        if (!wait) {
            mc_write("[DMA] stop timeout, reset required\r\n");
            return;
        }
        __DSB();
        for (unsigned j=0;j<N;j++) {
            if (data[i][j]!=UINT32_MAX) filled[i]++;
            /* FIFO data occupies only the low halfword. */
            if (j && (uint16_t)data[i][j]!=(uint16_t)data[i][j-1]) changes[i]++;
        }
        if (!(active&(1u<<i)) && filled[i]==N && changes[i] && data[i][N]==UINT32_MAX)
            good|=1u<<i;
        for (unsigned k=0;k<5;k++) R32(base+k*4)=saved[i][k];
    }
    DMA->DMA_CLEAR_INT_REG=0xf000;
    DMA->DMA_REQ_MUX4_REG=mux;
    SEGGER_RTT_printf(0,"[DMA] mask=%x active=%x polls=%u cycles=%u filled=%u,%u,%u,%u changes=%u,%u,%u,%u\r\n",
        good,active,polls,elapsed,filled[0],filled[1],filled[2],filled[3],
        changes[0],changes[1],changes[2],changes[3]);
}

enum bench_adc_mode { BENCH_FIFO, BENCH_DMA, BENCH_PADS };
typedef struct { unsigned rtc, div, pads; } adc_session_t;

static bool adc_acquire(adc_session_t *s, unsigned pads)
{
    if (NVIC_GetEnableIRQ(AUX_ADC_IRQn) || NVIC_GetPendingIRQ(AUX_ADC_IRQn) ||
        CRG_TOP->CLK_AMBA_REG_b.AUX_CLK_ENABLE || CRG_TOP->CLK_CTRL_REG_b.PLL_AUX_ENABLE ||
        CRG_PER->SET_CLK_COM_REG_b.AUXADC_ENABLE) {
        mc_write("[P1] AUX clock busy\r\n");
        return false;
    }
    if (pads) {
        if ((RTC->LDO_ENABLE2_REG & 0x78u) || (GPIO->P0_DATA_REG & (pads<<4))) {
            mc_write("[ADC] pads busy or digital high, disconnect external source\r\n");
            return false;
        }
        for (unsigned i=0;i<4;i++) {
            if (R32(GPIO_BASE+0x34+4*i)!=0x6000u || R32(GPIO_BASE+0x84+4*i)!=0x2200u) {
                mc_write("[ADC] pins busy\r\n");
                return false;
            }
        }
        /* P0_04..07 are the four dedicated ADC inputs. No pull-ups. */
        for (unsigned i=0;i<4;i++) if (pads & (1u<<i)) R32(GPIO_BASE+0x34+4*i)=0x601eu;
        RTC->LDO_ENABLE2_REG |= pads<<3;
    }
    *s=(adc_session_t){RTC->XADC12_CNTL_REG, CRG_TOP->AUX_CLK_DIV_REG, pads};
    RTC->XADC12_CNTL_REG=0x1582;
    RTC->XADC12_CNTL_REG_b.AUXADC12_BITNUM=0;
    CRG_TOP->AUX_CLK_DIV_REG=2;
    CRG_TOP->CLK_CTRL_REG_b.PLL_AUX_ENABLE=1;
    CRG_TOP->CLK_AMBA_REG_b.AUX_CLK_ENABLE=1;
    CRG_PER->SET_CLK_COM_REG_b.AUXADC_ENABLE=1;
    AUXADC->XADC12B_CTRL_REG_b.ADC12B_RESET=0;
    AUXADC->XADC12B_CTRL_REG_b.ADC12B_PWRDOEN=0;
    AUXADC->XADC12B_CTRL_REG_b.ADC12B_DATA_FORMAT=1;
    AUXADC->XADC12B_DMA_EN_REG=0;
    AUXADC->XADC12B_THR_INTR_MASK_REG=0;
    AUXADC->XADC12B_FIFO_INTR_MASK_REG=0;
    AUXADC->XADC12B_ST_SAMPLE_REG_b.XADC12B_SP_INTERVAL=4;
    return true;
}

static void adc_release(const adc_session_t *s)
{
    AUXADC->SWITCHING_MODE_REG=0;
    AUXADC->XADC12B_FIFO_INTR_MASK_REG=0;
    AUXADC->XADC12B_THR_INTR_MASK_REG=0;
    NVIC_ClearPendingIRQ(AUX_ADC_IRQn);
    if (s->pads) {
        RTC->LDO_ENABLE2_REG &= ~(s->pads<<3);
        for (unsigned i=0;i<4;i++) if (s->pads & (1u<<i)) R32(GPIO_BASE+0x34+4*i)=0x6000u;
    }
    AUXADC->XADC12B_CTRL_REG_b.ADC12B_PWRDOEN=1;
    CRG_PER->RESET_CLK_COM_REG_b.AUXADC_ENABLE=1;
    CRG_TOP->CLK_AMBA_REG_b.AUX_CLK_ENABLE=0;
    CRG_TOP->CLK_CTRL_REG_b.PLL_AUX_ENABLE=0;
    CRG_TOP->AUX_CLK_DIV_REG=s->div;
    RTC->XADC12_CNTL_REG=s->rtc;
}

static void bench_adc(enum bench_adc_mode mode)
{
    adc_session_t s;
    if (!adc_acquire(&s,mode==BENCH_PADS ? 15u : 0u)) return;
    if (mode==BENCH_DMA) {
        adc_dma_capture();
    } else {
        /* Half-full means four entries. Poll with NVIC disabled, no DMA requests. */
        unsigned count[4]={0}, raw[4]={0}, full=0;
        unsigned sum[4]={0},lo[4]={4095,4095,4095,4095},hi[4]={0};
        AUXADC->XADC12B_FIFO_INTR_MASK_REG=15;
        AUXADC->SWITCHING_MODE_REG=0x1f0;
        uint32_t start=ra_cycles();
        for (unsigned poll=0;poll<100000 && ra_cycles()-start<SystemCoreClock/100;poll++) {
            unsigned status=AUXADC->XADC12B_INTR_STATUS_REG;
            full|=(status>>4)&15;
            for (unsigned i=0;i<4;i++) {
                if (!(status&(1u<<i))) continue;
                for (int j=0;j<4;j++) {
                    raw[i]=R32(AUXADC_BASE+0x20+4*i)&65535;
                    if (mode==BENCH_PADS && count[i]>=8) {
                        unsigned code=raw[i]>>4;
                        sum[i]+=code;
                        if (code<lo[i]) lo[i]=code;
                        if (code>hi[i]) hi[i]=code;
                    }
                }
                count[i]+=4;
            }
        }
        unsigned cycles=ra_cycles()-start;
        AUXADC->SWITCHING_MODE_REG=0;
        AUXADC->XADC12B_FIFO_INTR_MASK_REG=0;
        NVIC_ClearPendingIRQ(AUX_ADC_IRQn);
        if (mode==BENCH_PADS) {
            for (unsigned i=0;i<4;i++) {
                if (count[i]<=8) {
                    SEGGER_RTT_printf(0,"[ADC] fifo=%u no samples\r\n",i);
                    continue;
                }
                unsigned n=count[i]-8;
                SEGGER_RTT_printf(0,"[ADC] fifo=%u n=%u min=%u avg=%u max=%u full=%u raw12 uncalibrated\r\n",
                    i,n,lo[i],(sum[i]+n/2)/n,hi[i],(full>>i)&1u);
            }
        } else {
            SEGGER_RTT_printf(0,"[P1] fifo cycles=%u full_bits=%x count=%u,%u,%u,%u raw=%u,%u,%u,%u\r\n",
                cycles,full,count[0],count[1],count[2],count[3],raw[0],raw[1],raw[2],raw[3]);
        }
    }
    adc_release(&s);
}

#include "fs_control.h"

static void bench_fault(void)
{
    fs_control_config_t cfg;
    fs_control_config_default(&cfg);
    cfg.precheck_ticks=1;
    fs_control_t ctl;
    const unsigned flags[]={FS_FAULT_HARDWARE,FS_FAULT_INPUT_OC,FS_FAULT_OUTPUT_OC,
        FS_FAULT_OUTPUT_OV,FS_FAULT_CALIBRATION,FS_FAULT_SENSOR};
    unsigned passed=0;
    for (unsigned j=0;j<6;j++) {
        fs_control_init(&ctl,&cfg);
        fs_control_input_t normal={.vin_v=18,.vout_v=5,.iin_valid=true,
            .calibration_valid=true,.enable_request=true};
        fs_control_input_t bad=normal;
        switch (flags[j]) {
            case FS_FAULT_HARDWARE: bad.hardware_fault_active=true; break;
            case FS_FAULT_INPUT_OC: bad.iin_a=cfg.iin_trip_a+1; break;
            case FS_FAULT_OUTPUT_OC: bad.iout_a=cfg.iout_trip_a+1; break;
            case FS_FAULT_OUTPUT_OV: bad.vout_v=cfg.vout_max_v+1; break;
            case FS_FAULT_CALIBRATION: bad.calibration_valid=false; break;
            case FS_FAULT_SENSOR: bad.iin_valid=false; break;
        }
        for (int i=0;i<4;i++) fs_control_step(&ctl,&normal);
        if (!ctl.out.outputs_enabled) continue;
        fs_control_step(&ctl,&bad);
        if (ctl.out.outputs_enabled || ctl.out.fault_latched!=flags[j]) continue;
        bad.enable_request=false;
        bad.clear_fault_request=true;
        fs_control_step(&ctl,&bad);
        if (!ctl.out.fault_latched || ctl.out.outputs_enabled) continue;
        normal.clear_fault_request=true;
        fs_control_step(&ctl,&normal);
        if (!ctl.out.fault_latched || ctl.out.outputs_enabled) continue;
        normal.enable_request=false;
        fs_control_step(&ctl,&normal);
        if (!ctl.out.fault_latched && !ctl.out.outputs_enabled) passed|=1u<<j;
    }
    SEGGER_RTT_printf(0,"[P1] synthetic fault mask=%x expected=3F\r\n",passed);
}

#include "ann.h"

static void bench_ann(void)
{
    uint32_t *times=pvPortMalloc(1000*sizeof(*times));
    if (!times) {
        mc_write("[AI] timing allocation failed\r\n");
        return;
    }
    unsigned errors=0;
    int8_t y[5];
    for (int i=0;i<1000;i++) {
        int j=i%50;
        uint32_t start=ra_cycles();
        ann(samples+4*j,y);
        times[i]=ra_cycles()-start;
        for (int k=0;k<5;k++) errors+=y[k]!=expected[5*j+k];
        if (j==49) vTaskDelay(1);
    }
    for (int i=1;i<1000;i++) {
        unsigned v=times[i];
        int j=i;
        while (j && times[j-1]>v) {times[j]=times[j-1]; j--;}
        times[j]=v;
    }
    SEGGER_RTT_printf(0,"[AI] replay=1000 mismatches=%u cycles min=%u median=%u p99=%u max=%u\r\n",
        errors,times[0],(times[499]+times[500])/2,times[989],times[999]);
    vPortFree(times);
    SEGGER_RTT_printf(0,"[AI] heap=%u min=%u\r\n",
        xPortGetFreeHeapSize(),xPortGetMinimumEverFreeHeapSize());
}
