#ifndef BB_CONTROL_H
#define BB_CONTROL_H

#include "vtest_control.h"

enum { VT_VI, VT_II, VT_VO, VT_IO, BB_CHANNELS };
enum { BB_FRAMES=6, BB_MAX_MV=5000, BB_HZ=10000, BB_STEP=VT_HZ/BB_HZ };
enum { BB_CURRENT_TRIP_CODE=1000 };
/* This U16 board only. VI: 1217.500 / 1461.234375 codes at 10 / 12 V.
 * VO: 2.89 / 5.77 V means in bb_vo_divider.csv, checked at 4.81 V. */
static const vt_cal_t bb_vi_ref={0.008205654f,0.009616001f};
static const vt_cal_t bb_vo_ref={0.008215081f,-0.041472698f};
typedef struct {
    fs_control_t ctl;
    fs_gate_test_t loop;
    unsigned tick, last, packets, low_samples, ramp_ticks;
    uint16_t trip_channel, trip_code;
    float vin, iin, vout, iout, peak, residual;
} bb_control_t;

/* Reference values are mV for VI/VO, mA for II/IO. */
static bool bb_fit(vt_cal_t *c, vt_point_t a, vt_point_t b, unsigned channel)
{
    if (channel==VT_VI || channel==VT_VO) return vt_fit(c,a,b,channel==VT_VI);
    if (a.mv || !b.mv || b.mv>1000 || a.high>=b.low || b.high>=4095) return false;
    float gain=b.mv*0.001f/(b.code-a.code);
    if (gain*(4095-a.code)<=1.0f) return false;
    *c=(vt_cal_t){gain,-gain*a.code};
    return true;
}

static bool bb_start_cv(bb_control_t *v,unsigned ms,unsigned mv,unsigned ma,unsigned ovp_mv)
{
    *v=(bb_control_t){0};
    if (mv<1000 || mv>BB_MAX_MV || ma<10 || ma>1000 || ovp_mv<mv ||
        !fs_gate_test_start_voltage(&v->loop,mv/1000.0f,ms)) return false;
    v->loop.voltage_left_leg_limit=FS_GATE_TEST_VLEFT_MAX_LOW;
    v->loop.voltage_high_limit_v=fminf(v->loop.voltage_high_limit_v,ovp_mv/1000.0f);
    v->loop.requested_samples=v->loop.remaining_samples=ms*(BB_HZ/1000);
    fs_control_config_t cfg;
    fs_control_config_default(&cfg);
    cfg.control_hz=BB_HZ;
    cfg.voltage_only=true;
    cfg.precheck_ticks=BB_HZ/100;
    cfg.input_fault_debounce_ticks=BB_HZ/500;
    /* Keep the original 250 ms startup window. Start the slower sweep
     * at the fixture's lowest setpoint only after feedback has risen. */
    cfg.vout_target_v=FS_GATE_TEST_VTARGET_MIN_V;
    cfg.softstart_v_per_s=4.0f;
    cfg.vout_max_v=v->loop.voltage_high_limit_v;
    cfg.vin_start_min_v=10.0f;
    cfg.vin_run_min_v=9.0f;
    cfg.vin_max_v=13.5f;
    cfg.iin_limit_a=cfg.iin_trip_a=1.0f;
    cfg.iout_limit_a=cfg.iout_trip_a=ma/1000.0f;
    fs_control_init(&v->ctl,&cfg);
    return true;
}

/* Fixed reference setup for the archived offline replay. */
static bool bb_start(bb_control_t *v,unsigned ms)
{
    return bb_start_cv(v,ms,3000,1000,3750);
}

/* Both arms are programmable. Keep the 3 V fixture's F1 ceiling by
 * scaling both high times together, preserving the requested F1/E1. */
#ifdef MC_VTEST
BSP_PLACE_IN_SECTION(BSP_SECTION_CODE_IN_RAM)
#endif
static unsigned bb_plan(bb_control_t *v, bridge_pulse_t p[4])
{
    fs_control_output_t o=v->ctl.out;
    if (!v->loop.active || !o.outputs_enabled || v->low_samples) return 0;
    unsigned frames=BB_FRAMES;
    float requested=o.requested_ratio*v->ctl.cfg.pwm_duty_max;
    if (requested<v->ctl.cfg.pwm_duty_min) {
        v->residual+=requested*BB_FRAMES/v->ctl.cfg.pwm_duty_min;
        frames=(unsigned)v->residual;
        v->residual-=frames;
        if (!frames) {
            v->loop.left_leg_command=v->loop.right_leg_command=0.0f;
            return 0;
        }
    } else v->residual=0.0f;
    bridge_limit_pair(&o,v->loop.voltage_left_leg_limit);
    /* A long synchronous burst can return energy from the unloaded output.
     * If the commanded ratio undershoots VO by over 0.4 V, sample again
     * after one cycle. This does not change the per-conversion trip path. */
    if (o.state==FS_STATE_RUN &&
        o.left_leg_command*v->vin < o.right_leg_command*(v->vout-0.4f))
        frames=1;
    if (!bridge_timing(&o,p)) {
        fs_gate_test_advance(&v->loop,FS_GATE_TEST_ABORT_HARDWARE_FAULT);
        return 0;
    }
    v->loop.left_leg_command=o.left_leg_command;
    v->loop.right_leg_command=o.right_leg_command;
    return frames;
}

/* Test each 12-bit conversion before reading any calibration coefficient. */
#ifdef MC_VTEST
BSP_PLACE_IN_SECTION(BSP_SECTION_CODE_IN_RAM)
#endif
static inline fs_gate_test_abort_cause_t bb_current_code_fault(uint16_t code)
{
    if (code>=4095) return FS_GATE_TEST_ABORT_ADC_ERROR;
    return code>=BB_CURRENT_TRIP_CODE ? FS_GATE_TEST_ABORT_OVERCURRENT : FS_GATE_TEST_ABORT_NONE;
}

/* Check a current conversion even if another FIFO has not filled yet. */
#ifdef MC_VTEST
BSP_PLACE_IN_SECTION(BSP_SECTION_CODE_IN_RAM)
#endif
static inline fs_gate_test_abort_cause_t bb_current_sample(
    bb_control_t *v, const vt_cal_t cal[BB_CHANNELS], unsigned ch, uint16_t code)
{
    fs_gate_test_abort_cause_t fault=bb_current_code_fault(code);
    if (fault!=FS_GATE_TEST_ABORT_NONE) {
        v->trip_channel=ch;
        v->trip_code=code;
        return fault;
    }
    if (cal[ch].gain<=0) return FS_GATE_TEST_ABORT_NONE;
    float amps=vt_volts(cal[ch],code);
    if (ch==VT_II) v->iin=amps;
    else v->iout=amps;
    float trip=ch==VT_II ? v->ctl.cfg.iin_trip_a : v->ctl.cfg.iout_trip_a;
    if (fabsf(amps)>trip)
        return FS_GATE_TEST_ABORT_OVERCURRENT;
    return FS_GATE_TEST_ABORT_NONE;
}

/* Each FIFO has four conversions. Select real samples for the 100 us
 * control steps and commit only the most recent plan after all four. */
#ifdef MC_VTEST
BSP_PLACE_IN_SECTION(BSP_SECTION_CODE_IN_RAM)
#endif
static bool bb_update(bb_control_t *v, const vt_cal_t cal[BB_CHANNELS],
                      const uint16_t raw[BB_CHANNELS][VT_SAMPLES], uint32_t now)
{
    fs_gate_test_t *t=&v->loop;
    unsigned elapsed=now-v->last;
    if (!elapsed || elapsed>BB_STEP*VT_SAMPLES)
        return fs_gate_test_advance(t,FS_GATE_TEST_ABORT_ADC_ERROR);
    bool complete=false;
    for (unsigned i=0;i<VT_SAMPLES;i++) {
        v->vin=vt_volts(cal[VT_VI],raw[VT_VI][i]);
        v->vout=vt_volts(cal[VT_VO],raw[VT_VO][i]);
        if (v->vout>v->peak) v->peak=v->vout;
        if (!raw[VT_VI][i] || raw[VT_VI][i]>=4095 || raw[VT_VO][i]>=4095)
            return fs_gate_test_advance(t,FS_GATE_TEST_ABORT_ADC_ERROR);
        for (unsigned ch=VT_II;ch<BB_CHANNELS;ch+=2) {
            fs_gate_test_abort_cause_t fault=bb_current_sample(v,cal,ch,raw[ch][i]);
            if (fault!=FS_GATE_TEST_ABORT_NONE) return fs_gate_test_advance(t,fault);
        }
        unsigned when=v->last+elapsed*(i+1)/VT_SAMPLES;
        bool step=!complete && when-v->tick>=BB_STEP;
        float vin=step ? fs_gate_test_filter_vin(t,v->vin) : v->vin;
        fs_gate_test_abort_cause_t cause=fs_gate_test_measurement_abort_cause(
            vin,v->vout,t->voltage_high_limit_v);
        if (cause==FS_GATE_TEST_ABORT_VOUT_HIGH || cause==FS_GATE_TEST_ABORT_VOUT_LOW ||
            cause==FS_GATE_TEST_ABORT_ADC_ERROR) return fs_gate_test_advance(t,cause);
        if (v->vout>FS_GATE_TEST_VOUT_START_MAX_V) v->low_samples=0;
        else if (v->low_samples || t->voltage_filtered_v>FS_GATE_TEST_VOUT_START_MAX_V) {
            if (++v->low_samples>=VT_SAMPLES)
                return fs_gate_test_advance(t,FS_GATE_TEST_ABORT_VOUT_LOW);
        }
        if (!step) continue;
        v->tick+=BB_STEP;
        cause=fs_gate_test_confirm_abort_cause(t,cause);
        if (cause!=FS_GATE_TEST_ABORT_NONE) return fs_gate_test_advance(t,cause);
        fs_control_input_t in={.vin_v=vin,.vout_v=v->vout,.iin_a=v->iin,.iout_a=v->iout,
            .enable_request=true,.iin_valid=cal[VT_II].gain>0 && cal[VT_IO].gain>0,
            .current_raw_checked=true,
            .calibration_valid=cal[VT_VI].gain>0 && cal[VT_VO].gain>0};
        if (v->ctl.out.state==FS_STATE_RUN && v->ctl.cfg.vout_target_v<t->voltage_target_v) {
            /* 1.5 V/s after startup, independent of FIFO batching. */
            v->ctl.cfg.vout_target_v=fminf(t->voltage_target_v,
                FS_GATE_TEST_VTARGET_MIN_V+(++v->ramp_ticks)*(1.5f/BB_HZ));
        }
        /* During startup, carry at most half the 1 V feedforward ratio
         * into the next PI step. Preserve negative correction and RUN gains. */
        if (v->ctl.out.state==FS_STATE_SOFTSTART &&
            v->ctl.voltage_integrator*vin>0.5f*FS_GATE_TEST_VTARGET_MIN_V)
            v->ctl.voltage_integrator=0.5f*FS_GATE_TEST_VTARGET_MIN_V/vin;
        const fs_control_output_t *o=fs_control_step(&v->ctl,&in);
        if (o->fault_latched) return fs_gate_test_advance(t,FS_GATE_TEST_ABORT_HARDWARE_FAULT);
        t->voltage_reference_v=o->vout_reference_v;
        if (!t->voltage_filter_initialized) {
            t->voltage_filtered_v=v->vout;
            t->voltage_filter_initialized=true;
        } else t->voltage_filtered_v+=(v->vout-t->voltage_filtered_v)/512.0f;
        if (o->state==FS_STATE_RUN && t->voltage_filtered_v<=FS_GATE_TEST_VOUT_START_MAX_V)
            return fs_gate_test_advance(t,FS_GATE_TEST_ABORT_VOUT_LOW);
        /* Check the rest of the FIFO for faults after the last control
         * step. No more PI updates or pulse plans are due. */
        complete=t->remaining_samples==1;
        if (!complete && !fs_gate_test_advance(t,FS_GATE_TEST_ABORT_NONE)) return false;
    }
    if (complete) return fs_gate_test_advance(t,FS_GATE_TEST_ABORT_NONE);
    v->last=now;
    return true;
}

/* Offline voltage-only check. No current fit, gate plan or I/O. */
static inline bool bb_raw_check(float *result)
{
    fs_control_config_t cfg;
    fs_control_config_default(&cfg);
    cfg.control_hz=BB_HZ;
    fs_control_t pi;
    fs_control_init(&pi,&cfg);
    float model=0.0f;
    const float vin=vt_volts(bb_vi_ref,1461);
    for (unsigned k=1;k<=5*BB_HZ;k++) {
        float seconds=(float)k/BB_HZ;
        pi.out.vout_reference_v=fminf(3.0f,fminf(seconds*4.0f,1.0f+(seconds-0.25f)*0.5f));
        float code=roundf((model-bb_vo_ref.offset)/bb_vo_ref.gain);
        float ratio=fs_control_voltage_ratio(&pi,vin,vt_volts(bb_vo_ref,code));
        float loss=k>=BB_HZ*9/2 ? 0.30f : 0.0f;
        model+=(12.0f*ratio-loss-model)*(500.0f/BB_HZ);
    }
    *result=model;
    return !pi.out.outputs_enabled && fabsf(model-3.0f)<0.025f &&
           bb_current_code_fault(999)==FS_GATE_TEST_ABORT_NONE &&
           bb_current_code_fault(1000)==FS_GATE_TEST_ABORT_OVERCURRENT &&
           bb_current_code_fault(1001)==FS_GATE_TEST_ABORT_OVERCURRENT &&
           bb_current_code_fault(4095)==FS_GATE_TEST_ABORT_ADC_ERROR;
}

/* Offline 12 V -> 3 V check. Only local scratch data, no live calibration
 * or hardware calls. The 0.30 V disturbance stays on until the end. */
typedef struct {
    unsigned packets, f, e, final_f, final_e, oc_mask;
    float before, low, final;
} bb_replay_t;

/* Only for simulated feedback. G474 IIN was inferred, IOUT fitted on
 * the older ADC. Scale slopes by the nominal input ranges, not offsets. */
static const vt_cal_t bb_ii_replay={0.00145f*(1.4f/3.3f),0};
static const vt_cal_t bb_io_replay={0.004650547f*(1.4f/3.3f),0.016172591f};

static bool bb_replay(unsigned interval_us, bb_replay_t *r)
{
    const vt_cal_t cal[BB_CHANNELS]={bb_vi_ref,bb_ii_replay,bb_vo_ref,bb_io_replay};
    uint16_t raw[BB_CHANNELS][VT_SAMPLES];
    bb_control_t v;
    bridge_pulse_t p[4];
    *r=(bb_replay_t){.low=3.0f};
    if (!bb_start(&v,5000)) return false;
    for (unsigned us=interval_us;us<=5000000+interval_us;us+=interval_us) {
        uint16_t vo=(uint16_t)lroundf((r->final-bb_vo_ref.offset)/bb_vo_ref.gain);
        for (unsigned j=0;j<VT_SAMPLES;j++) {
            raw[VT_VI][j]=1461;
            raw[VT_II][j]=14;
            raw[VT_VO][j]=vo;
            raw[VT_IO][j]=5;
        }
        /* Branch from the running loop without disturbing the nominal run.
         * Both channels hit the raw limit before any current conversion.
         * Hold voltage near 3 V so an OVP trip cannot mask an OC test. */
        if (us>=4400000 && us-interval_us<4400000) {
            if (v.ctl.out.state!=FS_STATE_RUN || !v.ctl.out.outputs_enabled) return false;
            for (unsigned ch=VT_II;ch<BB_CHANNELS;ch+=2) {
                bb_control_t trip=v;
                raw[ch][VT_SAMPLES-1]=BB_CURRENT_TRIP_CODE;
                if (bb_update(&trip,cal,raw,us*(VT_HZ/1000000)) ||
                    trip.trip_code!=BB_CURRENT_TRIP_CODE || trip.trip_channel!=ch ||
                    trip.loop.abort_cause!=FS_GATE_TEST_ABORT_OVERCURRENT ||
                    trip.loop.stop_reason!=FS_GATE_TEST_STOP_ABORTED || bb_plan(&trip,p)) return false;
                raw[ch][VT_SAMPLES-1]=raw[ch][0];
                r->oc_mask|=1u<<ch;
            }
        }
        if (!bb_update(&v,cal,raw,us*(VT_HZ/1000000))) break;
        unsigned n=bb_plan(&v,p);
        if (n) r->packets++;
        r->final_f=n ? p[0].width : 0;
        r->final_e=n ? p[2].width : 0;
        float dc=n ? 12.0f*p[0].width/p[2].width*n/BB_FRAMES : 0.0f;
        r->final+=interval_us*0.0005f*(dc-(us>=4500000 ? 0.30f : 0.0f)-r->final);
        if (us<4500000) {
            r->before=r->final;
            r->f=p[0].width;
            r->e=p[2].width;
        } else if (r->final<r->low) r->low=r->final;
    }
    return r->oc_mask==((1u<<VT_II)|(1u<<VT_IO)) &&
           v.loop.stop_reason==FS_GATE_TEST_STOP_COMPLETE && v.tick==5u*VT_HZ &&
           fabsf(r->before-3.0f)<0.025f && r->low<2.9f && fabsf(r->final-3.0f)<0.025f;
}
#endif
