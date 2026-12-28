#ifndef FS_CONTROL_H
#define FS_CONTROL_H

/* Pure control/state-machine layer; intentionally independent of RT-Thread. */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    FS_STATE_DISABLED = 0,
    FS_STATE_PRECHECK,
    FS_STATE_SOFTSTART,
    FS_STATE_RUN,
    FS_STATE_FAULT
} fs_state_t;

typedef enum
{
    FS_MODE_OFF = 0,
    FS_MODE_BUCK,
    FS_MODE_TRANSITION,
    FS_MODE_BOOST
} fs_mode_t;

enum
{
    FS_FAULT_NONE          = 0U,
    FS_FAULT_CALIBRATION   = 1U << 0,
    FS_FAULT_SENSOR        = 1U << 1,
    FS_FAULT_INPUT_UV      = 1U << 2,
    FS_FAULT_INPUT_OV      = 1U << 3,
    FS_FAULT_OUTPUT_OV     = 1U << 4,
    FS_FAULT_INPUT_OC      = 1U << 5,
    FS_FAULT_OUTPUT_OC     = 1U << 6,
    FS_FAULT_HARDWARE      = 1U << 7
};

typedef struct
{
    float control_hz;
    float vout_target_v;
    float vin_start_min_v;
    float vin_run_min_v;
    float vin_max_v;
    float vout_max_v;
    float iin_limit_a;
    float iout_limit_a;
    float iin_trip_a;
    float iout_trip_a;
    float voltage_kp;
    float voltage_ki;
    float current_foldback_gain;
    float input_limit_hysteresis_a;
    float input_limit_attack_per_s;
    float input_limit_release_per_s;
    float pwm_duty_min;
    float pwm_duty_max;
    float transition_low_ratio;
    float transition_high_ratio;
    float softstart_v_per_s;
    uint32_t precheck_ticks;
    uint32_t input_fault_debounce_ticks;
    bool voltage_only; /* Selects the regulator only. Sensor and trip checks remain active. */
} fs_control_config_t;

typedef struct
{
    float vin_v;
    float iin_a;
    float vout_v;
    float iout_a;
    bool iin_valid;
    bool current_raw_checked; /* Both raw inputs checked this step, CV only. */
    bool enable_request;
    bool clear_fault_request;
    bool calibration_valid;
    bool hardware_fault_active;
} fs_control_input_t;

typedef struct
{
    fs_state_t state;
    fs_mode_t mode;
    uint32_t fault_latched;
    bool outputs_enabled;
    float left_leg_command;
    float right_leg_command;
    float vout_reference_v;
    float requested_ratio;
    float input_current_ratio_ceiling;
    bool input_current_limiting;
} fs_control_output_t;

typedef struct
{
    fs_control_config_t cfg;
    fs_control_output_t out;
    float voltage_integrator;
    uint32_t precheck_count;
    uint32_t input_fault_count;
} fs_control_t;

void fs_control_config_default(fs_control_config_t *cfg);
void fs_control_init(fs_control_t *control, const fs_control_config_t *cfg);
/* Voltage feedforward + PI only. Updates the integrator, never enables pins. */
float fs_control_voltage_ratio(fs_control_t *control, float vin_v, float vout_v);
/* Split a voltage ratio into leg commands without authorizing any outputs. */
void fs_control_modulate(const fs_control_config_t *cfg, float ratio, fs_control_output_t *out);
const fs_control_output_t *fs_control_step(fs_control_t *control,
                                           const fs_control_input_t *input);
const char *fs_control_state_name(fs_state_t state);
const char *fs_control_mode_name(fs_mode_t mode);

#ifdef __cplusplus
}
#endif

#endif
