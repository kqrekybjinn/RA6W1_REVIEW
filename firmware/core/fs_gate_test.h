#ifndef FS_GATE_TEST_H
#define FS_GATE_TEST_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FS_GATE_TEST_SAMPLE_HZ       25000U
#define FS_GATE_TEST_MIN_DURATION_MS 10U
#define FS_GATE_TEST_MAX_DURATION_MS 2000U
#define FS_GATE_TEST_CHANNEL_COUNT   4U
#define FS_GATE_TEST_VTARGET_MIN_V   1.0f
#define FS_GATE_TEST_VTARGET_LOW_MAX_V 3.0f
#define FS_GATE_TEST_VTARGET_MID_MAX_V 6.5f
#define FS_GATE_TEST_VTARGET_MAX_V   8.0f
#define FS_GATE_TEST_VLEFT_MAX_LOW   0.18f
#define FS_GATE_TEST_VLEFT_MAX_MID   0.52f
#define FS_GATE_TEST_VLEFT_MAX_HIGH  0.70f
#define FS_GATE_TEST_ADC_PHASE_SWITCH_F 0.52f
#define FS_GATE_TEST_ADC_PHASE_EARLY 0.23f
#define FS_GATE_TEST_ADC_SEQUENCE_FRACTION 0.23529412f
#define FS_GATE_TEST_RIGHT_HIGH       0.88f
#define FS_GATE_TEST_PWM_PERIOD_US    10.0f
#define FS_GATE_TEST_VOUT_START_MAX_V 0.75f
#define FS_GATE_TEST_VOUT_OVERSHOOT_V 0.75f
#define FS_GATE_TEST_VOUT_ABSOLUTE_MAX_V 8.75f
#define FS_GATE_TEST_VMIN_DURATION_MS 500U
#define FS_GATE_TEST_VMAX_DURATION_MS 5000U
#define FS_GATE_TEST_VIN_CONFIRM_SAMPLES 8U

typedef enum
{
    FS_GATE_TEST_MODE_NONE = 0,
    FS_GATE_TEST_MODE_BUCK,
    FS_GATE_TEST_MODE_VOLTAGE_BUCK
} fs_gate_test_mode_t;

typedef enum
{
    FS_GATE_TEST_STOP_NONE = 0,
    FS_GATE_TEST_STOP_COMPLETE,
    FS_GATE_TEST_STOP_ABORTED,
    FS_GATE_TEST_STOPPED
} fs_gate_test_stop_reason_t;

typedef enum
{
    FS_GATE_TEST_ABORT_NONE = 0,
    FS_GATE_TEST_ABORT_VIN_LOW,
    FS_GATE_TEST_ABORT_VIN_HIGH,
    FS_GATE_TEST_ABORT_VOUT_LOW,
    FS_GATE_TEST_ABORT_VOUT_HIGH,
    FS_GATE_TEST_ABORT_HARDWARE_FAULT,
    FS_GATE_TEST_ABORT_ADC_ERROR,
    FS_GATE_TEST_ABORT_DEADLINE,
    FS_GATE_TEST_ABORT_OVERCURRENT
} fs_gate_test_abort_cause_t;

typedef struct
{
    bool active;
    fs_gate_test_mode_t mode;
    fs_gate_test_stop_reason_t stop_reason;
    fs_gate_test_abort_cause_t abort_cause;
    fs_gate_test_abort_cause_t vin_pending_abort_cause;
    uint32_t vin_abort_count;
    uint32_t requested_duration_ms;
    uint32_t requested_samples;
    uint32_t remaining_samples;
    uint32_t sample_count;
    float left_leg_command;
    float right_leg_command;
    float last_left_leg_command;
    float last_right_leg_command;
    float voltage_target_v;
    float voltage_high_limit_v;
    float voltage_reference_v;
    float voltage_integrator;
    float voltage_filtered_v;
    float voltage_left_leg_limit;
    float vin_filtered_v;
    bool voltage_filter_initialized;
    bool vin_filter_initialized;
    float window_min_left_leg_command;
    float window_max_left_leg_command;
    uint16_t min_vin_raw;
    uint16_t peak_iin_raw;
    uint16_t peak_vout_raw;
    uint16_t peak_iout_raw;
    uint32_t window_sample_count;
    uint32_t window_sum_raw[FS_GATE_TEST_CHANNEL_COUNT];
    uint16_t window_min_raw[FS_GATE_TEST_CHANNEL_COUNT];
    uint16_t window_max_raw[FS_GATE_TEST_CHANNEL_COUNT];
    uint16_t full_min_raw[FS_GATE_TEST_CHANNEL_COUNT];
    uint16_t full_max_raw[FS_GATE_TEST_CHANNEL_COUNT];
} fs_gate_test_t;

typedef struct
{
    bool initialized;
    bool enable_requested;
    bool outputs_active;
    bool hardware_fault_latched;
    bool adc_error_latched;
    bool fault_pin_active;
    bool control_fault_latched;
    float vin_v;
    float vout_v;
} fs_gate_test_guard_t;

void fs_gate_test_init(fs_gate_test_t *gate_test);
bool fs_gate_test_guard_allows(const fs_gate_test_guard_t *guard);
bool fs_gate_test_runtime_measurements_safe(float vin_v, float vout_v);
bool fs_gate_test_start(fs_gate_test_t *gate_test,
                        fs_gate_test_mode_t mode,
                        uint32_t duration_ms);
bool fs_gate_test_start_voltage(fs_gate_test_t *gate_test,
                                float target_v,
                                uint32_t duration_ms);
bool fs_gate_test_voltage_step(fs_gate_test_t *gate_test,
                               float vout_v);
float fs_gate_test_filter_vin(fs_gate_test_t *gate_test,
                              float vin_v);
float fs_gate_test_voltage_vout_limit(float target_v);
float fs_gate_test_adc_trigger_fraction(float left_leg_command);
uint32_t fs_gate_test_average_milli_raw(const fs_gate_test_t *gate_test,
                                        uint32_t channel);
void fs_gate_test_observe(fs_gate_test_t *gate_test,
                          uint16_t vin_raw,
                          uint16_t iin_raw,
                          uint16_t vout_raw,
                          uint16_t iout_raw);
bool fs_gate_test_advance(fs_gate_test_t *gate_test,
                          fs_gate_test_abort_cause_t abort_cause);
void fs_gate_test_stop(fs_gate_test_t *gate_test);
const char *fs_gate_test_mode_name(fs_gate_test_mode_t mode);
const char *fs_gate_test_stop_reason_name(
    fs_gate_test_stop_reason_t reason);
fs_gate_test_abort_cause_t fs_gate_test_measurement_abort_cause(
    float vin_v,
    float vout_v,
    float vout_high_limit_v);
fs_gate_test_abort_cause_t fs_gate_test_confirm_abort_cause(
    fs_gate_test_t *gate_test,
    fs_gate_test_abort_cause_t cause);
const char *fs_gate_test_abort_cause_name(
    fs_gate_test_abort_cause_t cause);

#ifdef __cplusplus
}
#endif

#endif
