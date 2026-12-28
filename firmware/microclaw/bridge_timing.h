#ifndef BRIDGE_TIMING_H
#define BRIDGE_TIMING_H

#include "fs_control.h"

/* EK-RA6W1, 40 MHz. Both ends of each period reserve half a blanking
 * interval. Width and delay are specified at the pad, not in register units. */
enum { BR_PERIOD = 400, BR_BLANK = 16, BR_FRAMES = 8 };
typedef struct { unsigned delay, width; } bridge_pulse_t;

/* Scale both bridge commands together to keep their ratio unchanged. */
static inline void bridge_limit_pair(fs_control_output_t *o, float left_max)
{
    if (o->left_leg_command>left_max) {
        o->right_leg_command*=left_max/o->left_leg_command;
        o->left_leg_command=left_max;
    }
}

#ifdef MC_VTEST
BSP_PLACE_IN_SECTION(BSP_SECTION_CODE_IN_RAM)
#endif
static bool bridge_timing(const fs_control_output_t *o, bridge_pulse_t pulse[4])
{
    const float duty[] = {o->left_leg_command, o->right_leg_command};
    for (unsigned leg = 0; leg < 2; ++leg) {
        if (!(duty[leg] >= 0.05f && duty[leg] <= 0.88f)) return false;
        unsigned high = (unsigned)(duty[leg] * BR_PERIOD + 0.5f);
        pulse[2*leg] = (bridge_pulse_t){BR_BLANK / 2, high};
        pulse[2*leg+1] = (bridge_pulse_t){BR_BLANK / 2 + high + BR_BLANK,
                                         BR_PERIOD - high - 2*BR_BLANK};
    }
    return true;
}

/* TIMER5 captures rise/fall on A and B. A and B are either a high/low
 * pair or both high sides. Unsigned deltas also work across a counter wrap. */
typedef struct {
    unsigned period_min, period_max, gap_min, gap_max, skew_max, bad;
} bridge_check_t;

static inline bridge_check_t bridge_check(const uint32_t edge[4][BR_FRAMES],
                                   unsigned a, unsigned b, bool sync)
{
    bridge_check_t r = {.period_min=UINT32_MAX, .gap_min=UINT32_MAX};
    for (unsigned n=0; n<BR_FRAMES; n++) {
        unsigned wa=edge[1][n]-edge[0][n], wb=edge[3][n]-edge[2][n];
        if (wa<a-1 || wa>a+1 || wb<b-1 || wb>b+1) r.bad++;
        if (n) {
            unsigned period=edge[0][n]-edge[0][n-1];
            if (period<r.period_min) r.period_min=period;
            if (period>r.period_max) r.period_max=period;
            if (period<BR_PERIOD-1 || period>BR_PERIOD+1) r.bad++;
        }
        if (sync) {
            unsigned s=edge[2][n]-edge[0][n];
            if (s > UINT32_MAX/2) s=0u-s;
            if (s>r.skew_max) r.skew_max=s;
            if (s>1) r.bad++;
        } else {
            unsigned gaps[]={edge[2][n]-edge[1][n], n ? edge[0][n]-edge[3][n-1] : 0};
            for (unsigned j=0; j<(n ? 2u : 1u); j++) {
                if (gaps[j]<r.gap_min) r.gap_min=gaps[j];
                if (gaps[j]>r.gap_max) r.gap_max=gaps[j];
                if (gaps[j]<BR_BLANK-2 || gaps[j]>BR_BLANK+2) r.bad++;
            }
        }
    }
    return r;
}
#endif
