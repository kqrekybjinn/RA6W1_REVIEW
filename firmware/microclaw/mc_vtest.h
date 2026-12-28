/* U16 has four drive and four sense signals. Use finite one-shots with
 * ADC supervision. There is no independent hardware fault input on U16. */
#include "bb_control.h"
#include "mc_assistant.h"

static const char *const vt_names[]={"vin","iin","vout","iout"};
static vt_cal_t vt_cal[BB_CHANNELS]={[VT_VI]=bb_vi_ref,[VT_VO]=bb_vo_ref};
static vt_point_t vt_first[BB_CHANNELS];
static bb_control_t vt;
static volatile bool vt_running;
volatile bool mc_cv_latched;
volatile bool mc_cv_active;
volatile int16_t mc_cv_out_mv;
static uint32_t vt_generation;
static uint16_t vt_raw[BB_CHANNELS][VT_SAMPLES];
static unsigned vt_have,vt_start;
static volatile unsigned vt_flags,vt_irq_count,vt_stop_vo;
static volatile int16_t vt_trace[10];
static unsigned vt_warm_us;

/* Cold start only. No trigger can be sent until two complete batches
 * have been discarded. The running FIFO deadline stays at 400 us. */
static bool vt_warmup(void)
{
    unsigned start=ra_cycles(),started=ra_uptime_ms();
    AUXADC->XADC12B_FIFO_INTR_MASK_REG=0xff;
    AUXADC->SWITCHING_MODE_REG=0x1f0;
    for (unsigned group=0;group<2;group++) {
        unsigned flags;
        do {
            flags=AUXADC->XADC12B_INTR_STATUS_REG;
            if ((flags&0xf0u) || ra_uptime_ms()-started>10u) {
                vt_flags=flags;
                return false;
            }
        } while ((flags&VT_ADC_MASK)!=VT_ADC_MASK);
        for (unsigned i=0;i<VT_SAMPLES;i++)
            for (unsigned j=0;j<BB_CHANNELS;j++) (void)R32(AUXADC_BASE+0x20+4*j);
    }
    vt_warm_us=(ra_cycles()-start)/(SystemCoreClock/1000000u);
    return true;
}

unsigned mc_cv_check(const mc_supply_t *s)
{
    if (vt_running || mc_cv_latched || mc_eco || !oled_outputs_off()) return CV_FAULT;
    if (s->mode || s->mv<1000 || s->mv>BB_MAX_MV || s->ma<10 || s->ma>1000) return CV_RANGE;
    if (!(vt_cal[VT_VI].gain>0 && vt_cal[VT_VO].gain>0)) return CV_CAL;
    return CV_LOCAL;
}

/* Read the four ADC inputs with the power switches inactive.
 * Exclude the first eight samples. Never enable or reroute a PWM pad. */
static bool vt_measure(vt_point_t pt[BB_CHANNELS])
{
    adc_session_t adc;
    if (!adc_acquire(&adc,VT_ADC_MASK)) return false;
    unsigned sum[BB_CHANNELS]={0},n=0,first=0,last=0;
    for (unsigned i=0;i<BB_CHANNELS;i++) pt[i]=(vt_point_t){.low=4095};
    if (!vt_warmup()) {
        adc_release(&adc);
        SEGGER_RTT_printf(0,"[VT] warmup failed flags=%u\r\n",vt_flags);
        return false;
    }
    unsigned start=ra_uptime_ms();
    while (n<64 && ra_uptime_ms()-start<10u) {
        unsigned f=AUXADC->XADC12B_INTR_STATUS_REG;
        if (f&0xf0u) break;
        if ((f&VT_ADC_MASK)!=VT_ADC_MASK) continue;
        if (n==0) first=ra_cycles();
        if (n==60) last=ra_cycles();
        for (unsigned j=0;j<VT_SAMPLES;j++,n++) {
            for (unsigned i=0;i<BB_CHANNELS;i++) {
                unsigned code=(R32(AUXADC_BASE+0x20+4*i)>>4)&4095u;
                sum[i]+=code;
                if (code<pt[i].low) pt[i].low=code;
                if (code>pt[i].high) pt[i].high=code;
            }
        }
    }
    adc_release(&adc);
    if (n!=64) { mc_write("[VT] incomplete ADC scan\r\n"); return false; }
    SEGGER_RTT_printf(0,"[VT] block_ns=%u cpu_hz=%u warm_us=%u\r\n",
        (unsigned)(((uint64_t)(last-first)*1000000000u)/(15ULL*SystemCoreClock)),SystemCoreClock,vt_warm_us);
    for (unsigned i=0;i<BB_CHANNELS;i++) {
        pt[i].code=(float)sum[i]/64.0f;
        SEGGER_RTT_printf(0,"[VT] %s n=64 raw_x1000=%u min=%u max=%u\r\n",
            vt_names[i],(sum[i]*1000u+32u)/64u,pt[i].low,pt[i].high);
    }
    return true;
}

static void vt_calibrate(unsigned channel, unsigned mv)
{
    vt_point_t measured[BB_CHANNELS];
    vt_point_t *a=&vt_first[channel];
    const bool current=channel==VT_II || channel==VT_IO;
    if (mv>(current ? 1000u : channel==VT_VI ? 13500u : 6500u)) {
        mc_write("[VT] reference out of range\r\n");
        return;
    }
    vt_cal[channel]=(vt_cal_t){0};
    if (!vt_measure(measured)) return;
    vt_point_t b=measured[channel];
    b.mv=mv;
    if (!a->high) {
        if (!b.high || b.high==4095 || mv>(current ? 0u : channel==VT_VI ? 12000u : 3000u)) {
            mc_write("[VT] invalid low point\r\n");
            return;
        }
        *a=b;
        mc_write("[VT] low point stored, high point required\r\n");
        return;
    }
    bool ok=bb_fit(&vt_cal[channel],*a,b,channel);
    *a=(vt_point_t){0};
    mc_write(ok ? "[VT] two points fitted in RAM\r\n" :
                  "[VT] bad span, repeat both points\r\n");
}

/* Called by AUX_ADC or by the task with this IRQ disabled. Disconnect
 * the four pads first, even if UART2 still has triggers in its FIFO. */
BSP_PLACE_IN_SECTION(BSP_SECTION_CODE_IN_RAM)
static void vt_end(fs_gate_test_abort_cause_t cause)
{
    bridge_disconnect();
    mc_cv_active=false;
    vt_stop_vo=(AUXADC->FIFO2_DATA_CURR_REG>>4)&4095u;
    AUXADC->SWITCHING_MODE_REG=0;
    AUXADC->XADC12B_FIFO_INTR_MASK_REG=0;
    AUXADC->XADC12B_THR_INTR_MASK_REG=0;
    NVIC_DisableIRQ(AUX_ADC_IRQn);
    if (vt.loop.active) {
        if (cause==FS_GATE_TEST_ABORT_NONE) fs_gate_test_stop(&vt.loop);
        else fs_gate_test_advance(&vt.loop,cause);
    }
    if (vt.loop.stop_reason==FS_GATE_TEST_STOP_ABORTED) mc_cv_latched=true;
    __DMB();
    vt_running=false;
}

/* All four one-shots must be between packets before changing either arm.
 * There is no repeating DMA. The UART FIFO contains at most six edges. */
BSP_PLACE_IN_SECTION(BSP_SECTION_CODE_IN_RAM)
static fs_gate_test_abort_cause_t vt_emit(const bridge_pulse_t p[4], unsigned frames)
{
    if (!bridge_load_widths(p)) return FS_GATE_TEST_ABORT_HARDWARE_FAULT;
    for (unsigned i=0;i<frames;i++) {
        if (UART2->UART2_FR_REG_b.TXFF) return FS_GATE_TEST_ABORT_HARDWARE_FAULT;
        *(volatile uint8_t *)&UART2->UART2_DR_REG=0xff;
    }
    __DSB();
    if ((br_timer[0]->TIMER_STATUS_REG | br_timer[1]->TIMER_STATUS_REG |
         br_timer[2]->TIMER_STATUS_REG | br_timer[3]->TIMER_STATUS_REG)&0x20cu)
        return FS_GATE_TEST_ABORT_HARDWARE_FAULT;
    /* A threshold event can arrive while the ISR is computing. UART TX
     * is still stopped here. Discard this packet before starting TX. */
    fs_gate_test_abort_cause_t cause=vt_adc_fault(AUXADC->XADC12B_INTR_STATUS_REG,VT_ADC_MASK);
    if (cause!=FS_GATE_TEST_ABORT_NONE) return cause;
    unsigned time=TIMER5->TIMER5_TIMER_VAL_REG-vt_start;
    if (time-vt.last>=VT_STEP || time+frames*BR_PERIOD>=vt.loop.requested_samples*BB_STEP)
        return FS_GATE_TEST_ABORT_DEADLINE;
    if (SEGGER_RTT_HASDATA(0) || vt_generation!=mc_supply_generation) {
        vt_end(FS_GATE_TEST_ABORT_NONE);
        return FS_GATE_TEST_ABORT_NONE;
    }
    UART2->UART2_CR_REG=0x101;
    mc_cv_active=true;
    vt.packets++;
    return FS_GATE_TEST_ABORT_NONE;
}

void vtest_adc_isr(void);
BSP_PLACE_IN_SECTION(BSP_SECTION_CODE_IN_RAM)
void vtest_adc_isr(void)
{
    const unsigned flags=AUXADC->XADC12B_INTR_STATUS_REG;
    vt_flags=flags;
    vt_irq_count++;
    fs_gate_test_abort_cause_t cause=vt_adc_fault(flags,vt_have);
    if (cause!=FS_GATE_TEST_ABORT_NONE) {
        vt_end(cause);
        return;
    }
    if (SEGGER_RTT_HASDATA(0) || vt_generation!=mc_supply_generation) {
        vt_end(FS_GATE_TEST_ABORT_NONE);
        return;
    }
    for (unsigned i=0;i<BB_CHANNELS;i++) {
        unsigned bit=1u<<i;
        if (!(flags&bit)) continue;
        for (unsigned j=0;j<VT_SAMPLES;j++) {
            uint16_t code=(uint16_t)((R32(AUXADC_BASE+0x20+4*i)>>4)&4095u);
            if ((i==VT_II || i==VT_IO) && code>=BB_CURRENT_TRIP_CODE) {
                vt_end(bb_current_sample(&vt,vt_cal,i,code));
                return;
            }
            vt_raw[i][j]=code;
        }
        vt_have|=bit;
    }
    if (vt_have!=VT_ADC_MASK) {
        /* A missing VI/VO batch must not postpone an existing current trip. */
        for (unsigned ch=VT_II;ch<BB_CHANNELS;ch+=2) {
            if (!(flags&(1u<<ch))) continue;
            for (unsigned j=0;j<VT_SAMPLES;j++) {
                cause=bb_current_sample(&vt,vt_cal,ch,vt_raw[ch][j]);
                if (cause!=FS_GATE_TEST_ABORT_NONE) { vt_end(cause); return; }
            }
        }
        return;
    }
    vt_have=0;
    unsigned now=TIMER5->TIMER5_TIMER_VAL_REG-vt_start;
    if (!bb_update(&vt,vt_cal,vt_raw,now)) {
        vt_end(vt.loop.abort_cause);
        return;
    }
    bridge_pulse_t p[4];
    mc_cv_out_mv=(int16_t)(vt.loop.voltage_filtered_v*1000.0f);
    if (vt.tick) vt_trace[(vt.tick-1u)/(VT_HZ/2u)]=mc_cv_out_mv;
    unsigned count=bb_plan(&vt,p);
    if (!vt.loop.active) { vt_end(vt.loop.abort_cause); return; }
    if (now+(BB_FRAMES+4u)*BR_PERIOD>=vt.loop.requested_samples*BB_STEP) return;
    if (count) {
        cause=vt_emit(p,count);
        if (cause!=FS_GATE_TEST_ABORT_NONE) vt_end(cause);
    }
}

static void vt_status(void)
{
    mc_supply_t s;
    supply_snapshot(&s);
    SEGGER_RTT_printf(0,"[CV] preset_mv=%u preset_ma=%u check=%u active=%u last_request=%u\r\n",
        (unsigned)s.mv,(unsigned)s.ma,mc_cv_check(&s),(unsigned)mc_cv_active,(unsigned)s.result);
    SEGGER_RTT_printf(0,"[BB] fs_control hz=%u target_mv=%u cal_vi_ii_vo_io=%u,%u,%u,%u\r\n",
        BB_HZ,(unsigned)s.mv,vt_cal[VT_VI].gain>0,vt_cal[VT_II].gain>0,vt_cal[VT_VO].gain>0,vt_cal[VT_IO].gain>0);
    SEGGER_RTT_printf(0,"[VT] protection=adc latch=%u idle=%u pads=%u current_trip_raw=%u\r\n",
        mc_cv_latched,oled_outputs_off(),(GPIO->P1_DATA_REG>>10)&15u,BB_CURRENT_TRIP_CODE);
    if (vt.loop.mode==FS_GATE_TEST_MODE_VOLTAGE_BUCK) {
        SEGGER_RTT_printf(0,"[VT] last=%s cause=%s packets=%u ticks=%u vin_mv=%d vout_mv=%d peak_mv=%d\r\n",
            fs_gate_test_stop_reason_name(vt.loop.stop_reason),fs_gate_test_abort_cause_name(vt.loop.abort_cause),
            vt.packets,vt.tick/BB_STEP,(int)(vt.vin*1000),(int)(vt.vout*1000),(int)(vt.peak*1000));
        if (vt.trip_code)
            SEGGER_RTT_printf(0,"[BB] trip_channel=%s trip_code=%u\r\n",
                vt_names[vt.trip_channel],(unsigned)vt.trip_code);
        if (vt.loop.voltage_filter_initialized) {
            int target=(int)(vt.loop.voltage_target_v*1000+0.5f);
            float mv=vt.loop.voltage_filtered_v*1000;
            int filtered=(int)(mv+(mv<0 ? -0.5f : 0.5f));
            SEGGER_RTT_printf(0,"[VT] target_mv=%d ref_mv=%d filtered_mv=%d error_mv=%d last_f_permille=%u last_e_permille=%u\r\n",
                target,(int)(vt.loop.voltage_reference_v*1000+0.5f),filtered,filtered-target,
                (unsigned)(vt.loop.last_left_leg_command*1000+0.5f),
                (unsigned)(vt.loop.last_right_leg_command*1000+0.5f));
            if (!vt.trip_code && vt_cal[VT_II].gain>0 && vt_cal[VT_IO].gain>0)
                SEGGER_RTT_printf(0,"[BB] mode=%s fault=%u iin_ma=%d iout_ma=%d\r\n",
                    fs_control_mode_name(vt.ctl.out.mode),vt.ctl.out.fault_latched,
                    (int)(vt.iin*1000),(int)(vt.iout*1000));
        }
    }
}

static bool vt_run(unsigned ms,const mc_supply_t *s)
{
    if (mc_cv_check(s)!=CV_LOCAL || vt_generation!=mc_supply_generation) {
        mc_write("[VT] blocked, check preset, calibration and latch\r\n");
        vt_status();
        return false;
    }
    vt_point_t point[BB_CHANNELS];
    if (!vt_measure(point)) return false;
    fs_gate_test_guard_t guard={
        .initialized=true,.outputs_active=!oled_outputs_off(),
        .control_fault_latched=mc_cv_latched,
        .vin_v=vt_volts(vt_cal[VT_VI],point[VT_VI].code),
        .vout_v=vt_volts(vt_cal[VT_VO],point[VT_VO].code)
    };
    if (!fs_gate_test_guard_allows(&guard) || !point[VT_VI].low || point[VT_VI].high>=4095 ||
        vt_volts(vt_cal[VT_VO],point[VT_VO].high)>FS_GATE_TEST_VOUT_START_MAX_V) {
        mc_write("[VT] start refused by VI/VO or latch\r\n");
        return false;
    }
    if (!bb_start_cv(&vt,ms,s->mv,s->ma,s->ovp_mv)) return false;
    /* Check both extrema before changing a single drive pin. The
     * current conversion is linear and either polarity can trip. */
    for (unsigned ch=VT_II;ch<BB_CHANNELS;ch+=2) {
        fs_gate_test_abort_cause_t cause=bb_current_sample(&vt,vt_cal,ch,point[ch].low);
        if (cause==FS_GATE_TEST_ABORT_NONE)
            cause=bb_current_sample(&vt,vt_cal,ch,point[ch].high);
        if (cause!=FS_GATE_TEST_ABORT_NONE) {
            fs_gate_test_advance(&vt.loop,cause);
            mc_cv_latched=true;
            vt_status();
            return false;
        }
    }
    bridge_session_t br;
    bridge_pulse_t initial[4];
    fs_control_output_t timing={.left_leg_command=0.05f,.right_leg_command=FS_GATE_TEST_RIGHT_HIGH};
    if (!bridge_timing(&timing,initial) || !bridge_open(&br,initial)) {
        fs_gate_test_stop(&vt.loop);
        return false;
    }
    adc_session_t adc;
    if (!adc_acquire(&adc,VT_ADC_MASK)) {
        fs_gate_test_stop(&vt.loop);
        bridge_close(&br);
        return false;
    }
    const unsigned priority=NVIC_GetPriority(AUX_ADC_IRQn);
    const unsigned over=AUXADC->XADC12B_INT_THR_OVER_REG;
    if (vt_generation!=mc_supply_generation || mc_cv_latched || !bridge_route()) {
        fs_gate_test_stop(&vt.loop);
        mc_write("[VT] preset changed or bridge unavailable\r\n");
        bridge_close(&br);
        adc_release(&adc);
        return false;
    }
    TIMER5->TIMER5_CTRL_REG=0x1c1;
    vt_irq_count=vt_warm_us=0;
    for (unsigned i=0;i<10;i++) vt_trace[i]=-1;
    if (!vt_warmup()) {
        vt_end(FS_GATE_TEST_ABORT_ADC_ERROR);
        goto release;
    }
    unsigned vo_limit=(unsigned)((vt.loop.voltage_high_limit_v-vt_cal[VT_VO].offset)/vt_cal[VT_VO].gain);
    AUXADC->XADC12B_INT_THR_OVER_REG=(vo_limit<<4)|1u;
    AUXADC->XADC12B_THR_INTR_CLR_REG=0xfffu;
    AUXADC->XADC12B_THR_INTR_MASK_REG=1u<<2;
    vt_have=0;
    NVIC_SetPriority(AUX_ADC_IRQn,1);
    NVIC_ClearPendingIRQ(AUX_ADC_IRQn);
    uint32_t start_ms=ra_uptime_ms();
    vt_start=TIMER5->TIMER5_TIMER_VAL_REG;
    vt_running=true;
    NVIC_EnableIRQ(AUX_ADC_IRQn);
    while (vt_running) {
        mc_oled_poll(false);
        vTaskDelay(1);
        NVIC_DisableIRQ(AUX_ADC_IRQn);
        if (!vt_running) break;
        unsigned now=TIMER5->TIMER5_TIMER_VAL_REG-vt_start;
        if (SEGGER_RTT_HASDATA(0) || vt_generation!=mc_supply_generation) vt_end(FS_GATE_TEST_ABORT_NONE);
        else if (now-vt.last>BB_STEP*VT_SAMPLES || ra_uptime_ms()-start_ms>ms+4u)
            vt_end(FS_GATE_TEST_ABORT_ADC_ERROR);
        else NVIC_EnableIRQ(AUX_ADC_IRQn);
    }
release:
    bridge_close(&br);
    mc_oled_poll(false);
    AUXADC->XADC12B_INT_THR_OVER_REG=over;
    AUXADC->XADC12B_THR_INTR_CLR_REG=0xfffu;
    NVIC_SetPriority(AUX_ADC_IRQn,priority);
    adc_release(&adc);
    SEGGER_RTT_printf(0,"[VT] warm_us=%u irq=%u flags=%u have=%u last=%u\r\n",vt_warm_us,vt_irq_count,vt_flags,vt_have,vt.last);
    SEGGER_RTT_printf(0,"[VT] stop_vo_raw=%u half_second_mv",vt_stop_vo);
    for (unsigned i=0;i<10;i++) SEGGER_RTT_printf(0," %d",(int)vt_trace[i]);
    mc_write("\r\n");
    vt_status();
    return vt.packets!=0;
}

/* The RTT diagnostic path. No command accepts a duty,
 * a raw ADC code, a calibration coefficient or a persistent enable. */
static void vt_command(const char *line)
{
    if (!strcmp(line,"fsp bbcheck")) {
        float voltage;
        bool raw_ok=bb_raw_check(&voltage);
        SEGGER_RTT_printf(0,"[BB] simulated=1 voltage_pi_mv=%d current_fit=0 raw_check=%u\r\n",
            (int)(voltage*1000+0.5f),raw_ok);
        bb_replay_t r;
        bool pass=bb_replay(192,&r) && raw_ok;
        SEGGER_RTT_printf(0,"[BB] simulated=1 pass=%u packets=%u F1/E1=%u/%u final_F1/E1=%u/%u\r\n",
            pass,r.packets,r.f,r.e,r.final_f,r.final_e);
        SEGGER_RTT_printf(0,"[BB] model_mv=%d dip_mv=%d final_mv=%d\r\n",
            (int)(r.before*1000+0.5f),(int)(r.low*1000+0.5f),(int)(r.final*1000+0.5f));
        SEGGER_RTT_printf(0,"[BB] replay_only g4_ref=1 iin_stop=%u iout_stop=%u\r\n",
            (r.oc_mask>>VT_II)&1u,(r.oc_mask>>VT_IO)&1u);
        return;
    }
    if (!strcmp(line,"fsp status") || !strcmp(line,"fsp supply") || !strcmp(line,"bridge status") ||
        !strcmp(line,"fsp disable")) {
        vt_status();
        return;
    }
    if (!strcmp(line,"fsp clear")) {
        if (!vt_running && oled_outputs_off()) mc_cv_latched=false;
        vt_status();
        return;
    }
    if (!strcmp(line,"fsp vraw")) {
        vt_point_t p[BB_CHANNELS];
        if (vt_measure(p)) {
            vt_cal_t vi=vt_cal[VT_VI].gain>0 ? vt_cal[VT_VI] : bb_vi_ref;
            float vin=vt_volts(vi,p[VT_VI].code);
            if (vin<9.0f || vin>13.5f) {
                mc_write("[BB] outside reference supply range, raw only\r\n");
                return;
            }
            for (unsigned i=0;i<BB_CHANNELS;i++) if (vt_cal[i].gain>0)
                SEGGER_RTT_printf(0,"[BB] %s_%s=%d\r\n",vt_names[i],(i&1u)?"ma":"mv",
                    (int)(vt_volts(vt_cal[i],p[i].code)*1000));
            if (vt_cal[VT_VI].gain<=0)
                SEGGER_RTT_printf(0,"[BB] vin_est_mv=%d uncalibrated\r\n",
                    (int)(vin*1000));
            if (vt_cal[VT_VO].gain<=0) {
                SEGGER_RTT_printf(0,"[BB] vout_est_mv=%d uncalibrated\r\n",
                    (int)lroundf(vt_volts(bb_vo_ref,p[VT_VO].code)*1000));
            }
        }
        return;
    }
    const char *const prefixes[]={"fsp vcal vin ","fsp vcal iin ","fsp vcal vout ","fsp vcal iout "};
    mc_supply_t preset;
    vt_generation=mc_supply_generation;
    supply_snapshot(&preset);
    char prefix[40];
    int prefix_len=snprintf(prefix,sizeof prefix,"fsp cv %u %u ",(unsigned)preset.mv,(unsigned)preset.ma);
    bool run=!strncmp(line,prefix,(size_t)prefix_len);
    if (preset.mv==3000 && !strncmp(line,"fsp vtest 3.0 ",14)) { run=true; prefix_len=14; }
    unsigned ch=0;
    while (ch<BB_CHANNELS && strncmp(line,prefixes[ch],strlen(prefixes[ch]))) ch++;
    if (ch<BB_CHANNELS || run) {
        const char *s=line+(run ? (size_t)prefix_len : strlen(prefixes[ch]));
        size_t digits=strspn(s,"0123456789");
        if (digits && digits<=5) {
            unsigned value=(unsigned)strtoul(s,NULL,10);
            if (!run && !s[digits]) { vt_calibrate(ch,value); return; }
            if (run && !strcmp(s+digits," confirm") &&
                value>=FS_GATE_TEST_VMIN_DURATION_MS && value<=FS_GATE_TEST_VMAX_DURATION_MS) {
                vt_run(value,&preset);
                return;
            }
        }
    }
    mc_write("[VT] fsp status | bbcheck | vraw | vcal vin/vout <mV> | vcal iin/iout <mA> | vtest 3.0 <500..5000 ms> confirm | disable | clear\r\n");
}
