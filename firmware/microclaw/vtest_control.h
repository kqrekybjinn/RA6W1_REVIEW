#ifndef VTEST_CONTROL_H
#define VTEST_CONTROL_H

#include <math.h>
#include "bridge_timing.h"
#include "fs_gate_test.h"

/* TIMER5 is free running at 40 MHz. The original two-channel fixture
 * uses 25 kHz. The four-channel controller has its own sample clock. */
enum { VT_HZ=40000000, VT_STEP=VT_HZ/FS_GATE_TEST_SAMPLE_HZ, VT_SAMPLES=4, VT_ADC_MASK=15u };
typedef struct { unsigned mv, low, high; float code; } vt_point_t;
typedef struct { float gain, offset; } vt_cal_t;
typedef struct {
    fs_gate_test_t loop;
    unsigned tick, last, packets, low_samples;
    float residual, vin, vout, peak;
} vt_control_t;

/* Reject unordered, overlapping or clipped measurements and fits that
 * cannot represent the required trip point. No G474 coefficients. */
static bool vt_fit(vt_cal_t *c, vt_point_t a, vt_point_t b, bool vin)
{
    const unsigned nominal=vin ? 12000u : 3000u;
    if (a.mv>=b.mv || a.mv>nominal || b.mv<nominal || a.high>=b.low ||
        b.high>=4095 || (vin && !a.low)) return false;
    float gain=(float)(b.mv-a.mv)*0.001f/(b.code-a.code);
    float offset=(float)a.mv*0.001f-gain*a.code;
    if (!(gain>0) || gain*4095+offset<=(vin ? 13.5f : 3.75f) ||
        offset>(vin ? 9.0f : FS_GATE_TEST_VOUT_START_MAX_V)) return false;
    *c=(vt_cal_t){gain,offset};
    return true;
}

static inline float vt_volts(vt_cal_t c, float code)
{
    return c.gain*code+c.offset;
}

/* AUXADC FIFO0 = VI, FIFO2 = VO. A new half FIFO for a channel already
 * consumed means that the pending plan no longer has the latest data. */
static inline fs_gate_test_abort_cause_t vt_adc_fault(unsigned flags, unsigned consumed)
{
    if (flags&(1u<<10)) return FS_GATE_TEST_ABORT_VOUT_HIGH;
    if (flags&((VT_ADC_MASK<<4)|consumed)) return FS_GATE_TEST_ABORT_ADC_ERROR;
    return FS_GATE_TEST_ABORT_NONE;
}

/* Sub-minimum requests accumulate high time, never round every small
 * positive PI command up to a full packet at the minimum duty. */
static inline unsigned vt_plan(vt_control_t *v, bridge_pulse_t p[4])
{
    float f=v->loop.left_leg_command;
    if (f<=0.0f || v->low_samples) { v->residual=0; return 0; }
    unsigned frames=BR_FRAMES;
    if (f<0.05f) {
        v->residual+=f*BR_FRAMES;
        frames=(unsigned)(v->residual/0.05f);
        v->residual-=frames*0.05f;
        if (!frames) return 0;
        f=0.05f;
    } else v->residual=0;
    fs_control_output_t cmd={.left_leg_command=f,.right_leg_command=v->loop.right_leg_command};
    if (f>FS_GATE_TEST_VLEFT_MAX_LOW || frames>BR_FRAMES || !bridge_timing(&cmd,p)) {
        fs_gate_test_advance(&v->loop,FS_GATE_TEST_ABORT_HARDWARE_FAULT);
        return 0;
    }
    return frames;
}

/* Work in chronological order. Check *every* VO conversion before committing
 * a packet. A late block cannot be made up with stale or repeated samples. */
static inline bool vt_update(vt_control_t *v, const vt_cal_t cal[2],
                      const uint16_t raw[2][VT_SAMPLES], uint32_t now)
{
    fs_gate_test_t *t=&v->loop;
    unsigned elapsed=now-v->last;
    if (!elapsed || elapsed>VT_STEP*VT_SAMPLES)
        return fs_gate_test_advance(t,FS_GATE_TEST_ABORT_ADC_ERROR);
    for (unsigned i=0;i<VT_SAMPLES;i++) {
        v->vin=vt_volts(cal[0],raw[0][i]);
        v->vout=vt_volts(cal[1],raw[1][i]);
        if (v->vout>v->peak) v->peak=v->vout;
        if (!raw[0][i] || raw[0][i]>=4095 || raw[1][i]>=4095)
            return fs_gate_test_advance(t,FS_GATE_TEST_ABORT_ADC_ERROR);
        unsigned sample_time=v->last+elapsed*(i+1)/VT_SAMPLES;
        bool step=sample_time-v->tick>=VT_STEP;
        float vin=step ? fs_gate_test_filter_vin(t,v->vin) : v->vin;
        fs_gate_test_abort_cause_t cause=fs_gate_test_measurement_abort_cause(
            vin,v->vout,t->voltage_high_limit_v);
        if (cause==FS_GATE_TEST_ABORT_VOUT_HIGH || cause==FS_GATE_TEST_ABORT_VOUT_LOW ||
            cause==FS_GATE_TEST_ABORT_ADC_ERROR)
            return fs_gate_test_advance(t,cause);
        /* Once output has risen, inhibit new packets on a low reading.
         * Count consecutive samples across FIFO boundaries, outside the PI. */
        if (v->vout>FS_GATE_TEST_VOUT_START_MAX_V) v->low_samples=0;
        else if (v->low_samples || t->voltage_filtered_v>FS_GATE_TEST_VOUT_START_MAX_V) {
            if (++v->low_samples>=VT_SAMPLES)
                return fs_gate_test_advance(t,FS_GATE_TEST_ABORT_VOUT_LOW);
        }
        if (!step) continue;
        v->tick+=VT_STEP;
        cause=fs_gate_test_confirm_abort_cause(t,cause);
        if (cause==FS_GATE_TEST_ABORT_NONE && !fs_gate_test_voltage_step(t,v->vout))
            cause=FS_GATE_TEST_ABORT_ADC_ERROR;
        /* A disconnected VO can look like a plausible zero. Require a
         * response above the pre-start ceiling by the end of the ramp. */
        if (cause==FS_GATE_TEST_ABORT_NONE && t->voltage_reference_v>=t->voltage_target_v &&
            t->voltage_filtered_v<=FS_GATE_TEST_VOUT_START_MAX_V) cause=FS_GATE_TEST_ABORT_VOUT_LOW;
        if (!fs_gate_test_advance(t,cause)) return false;
    }
    v->last=now;
    return true;
}
#endif
