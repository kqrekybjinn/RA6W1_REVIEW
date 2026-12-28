#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Shared setpoints only. Never expose these as measured values. */
typedef struct {
    uint32_t rev,ack;
    uint16_t mv,ma,ovp_mv,ocp_ma;
    uint8_t mode,enabled,source,result;
} mc_supply_t;
void supply_snapshot(mc_supply_t *s);
#ifdef MC_VTEST
enum { CV_OFF, CV_CURRENT, CV_CAL, CV_FAULT, CV_RANGE, CV_LOCAL, CV_ACTIVE };
unsigned mc_cv_check(const mc_supply_t *s);
extern volatile uint32_t mc_supply_generation;
extern volatile bool mc_cv_active, mc_cv_pending, mc_cv_latched;
bool supply_take_cv(mc_supply_t *s,uint32_t *generation);
void supply_end_cv(uint32_t generation,bool started);
extern volatile int16_t mc_cv_out_mv;
#endif

/* Register before starting the network task. Return false for stale or invalid data. */
typedef struct {
    int32_t vin_mv, iin_ma, vout_mv, iout_ma;
    bool fault, mppt;
} mc_power_snapshot_t;
typedef bool (*mc_power_reader_t)(mc_power_snapshot_t *sample);
void mc_set_power_reader(mc_power_reader_t read_power);

/* Network task only, after authentication. ASR supplies a complete UTF-8 transcript.
 * The synchronous speech sink must consume or copy the text before returning. */
typedef bool (*mc_speech_sink_t)(const char *text);
bool mc_voice_turn(const char *transcript, mc_speech_sink_t speak);
