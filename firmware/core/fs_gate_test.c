#include "fs_gate_test.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#define FS_GATE_TEST_OPEN_LEFT       0.08f
#define FS_GATE_TEST_VSOFTSTART_VPS  10.0f
#define FS_GATE_TEST_VOLTAGE_KP      0.005f
#define FS_GATE_TEST_VOLTAGE_KI      0.20f
#define FS_GATE_TEST_VFILTER_ALPHA   (1.0f / 512.0f)
#define FS_GATE_TEST_VIN_FILTER_ALPHA (1.0f / 64.0f)

static float fs_gate_test_clampf(float value, float low, float high)
{
    if (value < low)
    {
        return low;
    }
    if (value > high)
    {
        return high;
    }
    return value;
}

void fs_gate_test_init(fs_gate_test_t *gate_test)
{
    if (gate_test != NULL)
    {
        memset(gate_test, 0, sizeof(*gate_test));
    }
}

bool fs_gate_test_guard_allows(const fs_gate_test_guard_t *guard)
{
    if ((guard == NULL) || !guard->initialized ||
        guard->enable_requested || guard->outputs_active ||
        guard->hardware_fault_latched || guard->adc_error_latched ||
        guard->fault_pin_active || guard->control_fault_latched ||
        !isfinite(guard->vin_v) || !isfinite(guard->vout_v))
    {
        return false;
    }

    return (guard->vin_v >= 10.0f) && (guard->vin_v <= 13.0f) &&
           (guard->vout_v >= -0.25f) &&
           (guard->vout_v <= FS_GATE_TEST_VOUT_START_MAX_V);
}

bool fs_gate_test_runtime_measurements_safe(float vin_v, float vout_v)
{
    return fs_gate_test_measurement_abort_cause(
               vin_v,
               vout_v,
               4.5f) == FS_GATE_TEST_ABORT_NONE;
}

static bool fs_gate_test_start_common(fs_gate_test_t *gate_test,
                                      fs_gate_test_mode_t mode,
                                      uint32_t duration_ms)
{
    uint32_t channel;

    if ((gate_test == NULL) || gate_test->active ||
        (duration_ms < FS_GATE_TEST_MIN_DURATION_MS) ||
        (duration_ms > FS_GATE_TEST_VMAX_DURATION_MS))
    {
        return false;
    }

    gate_test->active = true;
    gate_test->mode = mode;
    gate_test->stop_reason = FS_GATE_TEST_STOP_NONE;
    gate_test->abort_cause = FS_GATE_TEST_ABORT_NONE;
    gate_test->vin_pending_abort_cause = FS_GATE_TEST_ABORT_NONE;
    gate_test->vin_abort_count = 0U;
    gate_test->requested_duration_ms = duration_ms;
    gate_test->requested_samples =
        duration_ms * (FS_GATE_TEST_SAMPLE_HZ / 1000U);
    gate_test->remaining_samples = gate_test->requested_samples;
    gate_test->sample_count = 0U;
    gate_test->left_leg_command = 0.0f;
    gate_test->right_leg_command = FS_GATE_TEST_RIGHT_HIGH;
    gate_test->last_left_leg_command = 0.0f;
    gate_test->last_right_leg_command = FS_GATE_TEST_RIGHT_HIGH;
    gate_test->voltage_target_v = 0.0f;
    gate_test->voltage_high_limit_v = 0.0f;
    gate_test->voltage_reference_v = 0.0f;
    gate_test->voltage_integrator = 0.0f;
    gate_test->voltage_filtered_v = 0.0f;
    gate_test->voltage_left_leg_limit = FS_GATE_TEST_VLEFT_MAX_LOW;
    gate_test->vin_filtered_v = 0.0f;
    gate_test->voltage_filter_initialized = false;
    gate_test->vin_filter_initialized = false;
    gate_test->window_min_left_leg_command = 1.0f;
    gate_test->window_max_left_leg_command = 0.0f;
    gate_test->min_vin_raw = UINT16_MAX;
    gate_test->peak_iin_raw = 0U;
    gate_test->peak_vout_raw = 0U;
    gate_test->peak_iout_raw = 0U;
    gate_test->window_sample_count = 0U;
    memset(gate_test->window_sum_raw,
           0,
           sizeof(gate_test->window_sum_raw));
    memset(gate_test->window_max_raw,
           0,
           sizeof(gate_test->window_max_raw));
    memset(gate_test->full_max_raw,
           0,
           sizeof(gate_test->full_max_raw));
    for (channel = 0U;
         channel < FS_GATE_TEST_CHANNEL_COUNT;
         channel++)
    {
        gate_test->window_min_raw[channel] = UINT16_MAX;
        gate_test->full_min_raw[channel] = UINT16_MAX;
    }
    return true;
}

float fs_gate_test_filter_vin(fs_gate_test_t *gate_test,
                              float vin_v)
{
    if ((gate_test == NULL) || !isfinite(vin_v))
    {
        return NAN;
    }

    if (!gate_test->vin_filter_initialized)
    {
        gate_test->vin_filtered_v = vin_v;
        gate_test->vin_filter_initialized = true;
    }
    else
    {
        gate_test->vin_filtered_v +=
            (vin_v - gate_test->vin_filtered_v) *
            FS_GATE_TEST_VIN_FILTER_ALPHA;
    }
    return gate_test->vin_filtered_v;
}

bool fs_gate_test_start(fs_gate_test_t *gate_test,
                        fs_gate_test_mode_t mode,
                        uint32_t duration_ms)
{
    if ((mode != FS_GATE_TEST_MODE_BUCK) ||
        (duration_ms > FS_GATE_TEST_MAX_DURATION_MS) ||
        !fs_gate_test_start_common(gate_test, mode, duration_ms))
    {
        return false;
    }

    /*
     * The former 0.22 command reached the 4.5 V guard in 23.2 ms at
     * 10.561 V / 200 ohm.  Keep this open-loop fallback deliberately below
     * the new voltage-loop ceiling; current calibration uses vtest instead.
     */
    gate_test->left_leg_command = FS_GATE_TEST_OPEN_LEFT;
    gate_test->last_left_leg_command =
        gate_test->left_leg_command;
    return true;
}

bool fs_gate_test_start_voltage(fs_gate_test_t *gate_test,
                                float target_v,
                                uint32_t duration_ms)
{
    if (!isfinite(target_v) ||
        (target_v < FS_GATE_TEST_VTARGET_MIN_V) ||
        (target_v > FS_GATE_TEST_VTARGET_MAX_V) ||
        (duration_ms < FS_GATE_TEST_VMIN_DURATION_MS) ||
        (duration_ms > FS_GATE_TEST_VMAX_DURATION_MS) ||
        !fs_gate_test_start_common(gate_test,
                                   FS_GATE_TEST_MODE_VOLTAGE_BUCK,
                                   duration_ms))
    {
        return false;
    }

    gate_test->voltage_target_v = target_v;
    gate_test->voltage_high_limit_v = fs_gate_test_voltage_vout_limit(target_v);
    if (target_v <= FS_GATE_TEST_VTARGET_LOW_MAX_V)
    {
        gate_test->voltage_left_leg_limit =
            FS_GATE_TEST_VLEFT_MAX_LOW;
    }
    else if (target_v <= FS_GATE_TEST_VTARGET_MID_MAX_V)
    {
        gate_test->voltage_left_leg_limit =
            FS_GATE_TEST_VLEFT_MAX_MID;
    }
    else
    {
        gate_test->voltage_left_leg_limit =
            FS_GATE_TEST_VLEFT_MAX_HIGH;
    }
    return true;
}

bool fs_gate_test_voltage_step(fs_gate_test_t *gate_test,
                               float vout_v)
{
    const float dt = 1.0f / (float)FS_GATE_TEST_SAMPLE_HZ;
    float error_v;
    float candidate_integrator;
    float command;

    if ((gate_test == NULL) || !gate_test->active ||
        (gate_test->mode != FS_GATE_TEST_MODE_VOLTAGE_BUCK) ||
        !isfinite(vout_v))
    {
        return false;
    }

    if (!gate_test->voltage_filter_initialized)
    {
        gate_test->voltage_filtered_v = vout_v;
        gate_test->voltage_filter_initialized = true;
    }
    else
    {
        gate_test->voltage_filtered_v +=
            (vout_v - gate_test->voltage_filtered_v) *
            FS_GATE_TEST_VFILTER_ALPHA;
    }

    gate_test->voltage_reference_v +=
        FS_GATE_TEST_VSOFTSTART_VPS * dt;
    if (gate_test->voltage_reference_v >
        gate_test->voltage_target_v)
    {
        gate_test->voltage_reference_v =
            gate_test->voltage_target_v;
    }

    error_v = gate_test->voltage_reference_v -
              gate_test->voltage_filtered_v;
    candidate_integrator =
        gate_test->voltage_integrator +
        (FS_GATE_TEST_VOLTAGE_KI * error_v * dt);
    candidate_integrator =
        fs_gate_test_clampf(candidate_integrator,
                            0.0f,
                            gate_test->voltage_left_leg_limit);
    command = (FS_GATE_TEST_VOLTAGE_KP * error_v) +
              candidate_integrator;

    /*
     * Freeze positive wind-up at the ceiling, but always allow the
     * integrator to unwind when VOUT is above reference.
     */
    if ((command < gate_test->voltage_left_leg_limit) ||
        (error_v < 0.0f))
    {
        gate_test->voltage_integrator = candidate_integrator;
    }
    gate_test->left_leg_command =
        fs_gate_test_clampf(
            (FS_GATE_TEST_VOLTAGE_KP * error_v) +
                gate_test->voltage_integrator,
            0.0f,
            gate_test->voltage_left_leg_limit);
    gate_test->right_leg_command = FS_GATE_TEST_RIGHT_HIGH;
    gate_test->last_left_leg_command =
        gate_test->left_leg_command;
    gate_test->last_right_leg_command =
        gate_test->right_leg_command;
    if (gate_test->remaining_samples <=
        (gate_test->requested_samples / 2U))
    {
        if (gate_test->left_leg_command <
            gate_test->window_min_left_leg_command)
        {
            gate_test->window_min_left_leg_command =
                gate_test->left_leg_command;
        }
        if (gate_test->left_leg_command >
            gate_test->window_max_left_leg_command)
        {
            gate_test->window_max_left_leg_command =
                gate_test->left_leg_command;
        }
    }
    return true;
}

float fs_gate_test_voltage_vout_limit(float target_v)
{
    if (!isfinite(target_v) ||
        (target_v < FS_GATE_TEST_VTARGET_MIN_V) ||
        (target_v > FS_GATE_TEST_VTARGET_MAX_V))
    {
        return NAN;
    }

    return fminf(FS_GATE_TEST_VOUT_ABSOLUTE_MAX_V,
                 target_v + FS_GATE_TEST_VOUT_OVERSHOOT_V);
}

float fs_gate_test_adc_trigger_fraction(float left_leg_command)
{
    float bounded_command;

    if (!isfinite(left_leg_command))
    {
        left_leg_command = FS_GATE_TEST_ADC_PHASE_SWITCH_F;
    }
    if (left_leg_command > FS_GATE_TEST_ADC_PHASE_SWITCH_F)
    {
        return FS_GATE_TEST_ADC_PHASE_EARLY;
    }

    bounded_command = fmaxf(left_leg_command, 0.0f);
    /*
     * Center the complete four-rank sequence in the quiet interval from
     * the F falling edge to the fixed 88% E edge.  A fixed 58% trigger is
     * centered only near F=52%; at the measured F=37.4..41.3% it sampled
     * IOUT at different ripple phases for the same DC load current.
     */
    return (bounded_command + FS_GATE_TEST_RIGHT_HIGH -
            FS_GATE_TEST_ADC_SEQUENCE_FRACTION) * 0.5f;
}

uint32_t fs_gate_test_average_milli_raw(const fs_gate_test_t *gate_test,
                                        uint32_t channel)
{
    uint64_t scaled_sum;

    if ((gate_test == NULL) ||
        (channel >= FS_GATE_TEST_CHANNEL_COUNT) ||
        (gate_test->window_sample_count == 0U))
    {
        return 0U;
    }

    scaled_sum = ((uint64_t)gate_test->window_sum_raw[channel] * 1000ULL) +
                 ((uint64_t)gate_test->window_sample_count / 2ULL);
    return (uint32_t)(scaled_sum /
                      (uint64_t)gate_test->window_sample_count);
}

void fs_gate_test_observe(fs_gate_test_t *gate_test,
                          uint16_t vin_raw,
                          uint16_t iin_raw,
                          uint16_t vout_raw,
                          uint16_t iout_raw)
{
    const uint16_t raw[FS_GATE_TEST_CHANNEL_COUNT] =
    {
        vin_raw, iin_raw, vout_raw, iout_raw
    };
    uint32_t channel;

    if ((gate_test == NULL) || !gate_test->active)
    {
        return;
    }

    gate_test->sample_count++;
    if (vin_raw < gate_test->min_vin_raw)
    {
        gate_test->min_vin_raw = vin_raw;
    }
    if (iin_raw > gate_test->peak_iin_raw)
    {
        gate_test->peak_iin_raw = iin_raw;
    }
    if (vout_raw > gate_test->peak_vout_raw)
    {
        gate_test->peak_vout_raw = vout_raw;
    }
    if (iout_raw > gate_test->peak_iout_raw)
    {
        gate_test->peak_iout_raw = iout_raw;
    }
    for (channel = 0U;
         channel < FS_GATE_TEST_CHANNEL_COUNT;
         channel++)
    {
        if (raw[channel] < gate_test->full_min_raw[channel])
        {
            gate_test->full_min_raw[channel] = raw[channel];
        }
        if (raw[channel] > gate_test->full_max_raw[channel])
        {
            gate_test->full_max_raw[channel] = raw[channel];
        }
    }

    /*
     * Ignore startup charging and accumulate the second half of the pulse.
     * At the 5 s voltage-test maximum this is 62,500 samples, so a 12-bit
     * sum remains
     * comfortably inside uint32_t.
     */
    if (gate_test->remaining_samples >
        (gate_test->requested_samples / 2U))
    {
        return;
    }

    gate_test->window_sample_count++;
    for (channel = 0U;
         channel < FS_GATE_TEST_CHANNEL_COUNT;
         channel++)
    {
        gate_test->window_sum_raw[channel] += raw[channel];
        if (raw[channel] < gate_test->window_min_raw[channel])
        {
            gate_test->window_min_raw[channel] = raw[channel];
        }
        if (raw[channel] > gate_test->window_max_raw[channel])
        {
            gate_test->window_max_raw[channel] = raw[channel];
        }
    }
}

bool fs_gate_test_advance(fs_gate_test_t *gate_test,
                          fs_gate_test_abort_cause_t abort_cause)
{
    if ((gate_test == NULL) || !gate_test->active)
    {
        return false;
    }
    if ((abort_cause != FS_GATE_TEST_ABORT_NONE) ||
        (gate_test->remaining_samples == 0U))
    {
        gate_test->abort_cause = abort_cause;
        gate_test->stop_reason =
            (abort_cause != FS_GATE_TEST_ABORT_NONE) ?
            FS_GATE_TEST_STOP_ABORTED :
            FS_GATE_TEST_STOP_COMPLETE;
        fs_gate_test_stop(gate_test);
        return false;
    }

    gate_test->remaining_samples--;
    if (gate_test->remaining_samples == 0U)
    {
        gate_test->stop_reason = FS_GATE_TEST_STOP_COMPLETE;
        fs_gate_test_stop(gate_test);
        return false;
    }
    return true;
}

void fs_gate_test_stop(fs_gate_test_t *gate_test)
{
    if (gate_test == NULL)
    {
        return;
    }
    if (gate_test->active)
    {
        if (gate_test->stop_reason == FS_GATE_TEST_STOP_NONE)
        {
            gate_test->stop_reason = FS_GATE_TEST_STOPPED;
        }
        gate_test->last_left_leg_command =
            gate_test->left_leg_command;
        gate_test->last_right_leg_command =
            gate_test->right_leg_command;
    }
    gate_test->active = false;
    gate_test->remaining_samples = 0U;
    gate_test->left_leg_command = 0.0f;
    gate_test->right_leg_command = 0.0f;
}

const char *fs_gate_test_mode_name(fs_gate_test_mode_t mode)
{
    if (mode == FS_GATE_TEST_MODE_BUCK)
    {
        return "BUCK_OPEN";
    }
    if (mode == FS_GATE_TEST_MODE_VOLTAGE_BUCK)
    {
        return "BUCK_VLOOP";
    }
    return "OFF";
}

const char *fs_gate_test_stop_reason_name(
    fs_gate_test_stop_reason_t reason)
{
    switch (reason)
    {
    case FS_GATE_TEST_STOP_COMPLETE:
        return "COMPLETE";
    case FS_GATE_TEST_STOP_ABORTED:
        return "ABORTED";
    case FS_GATE_TEST_STOPPED:
        return "STOPPED";
    case FS_GATE_TEST_STOP_NONE:
    default:
        return "NONE";
    }
}

fs_gate_test_abort_cause_t fs_gate_test_measurement_abort_cause(
    float vin_v,
    float vout_v,
    float vout_high_limit_v)
{
    if (!isfinite(vin_v) || !isfinite(vout_v) ||
        !isfinite(vout_high_limit_v))
    {
        return FS_GATE_TEST_ABORT_ADC_ERROR;
    }
    /* VIN needs confirmation. Never let a simultaneous VIN excursion hide
     * an output fault that has to stop the bridge on this conversion. */
    if (vout_v < -0.25f)
    {
        return FS_GATE_TEST_ABORT_VOUT_LOW;
    }
    if (vout_v > vout_high_limit_v)
    {
        return FS_GATE_TEST_ABORT_VOUT_HIGH;
    }
    if (vin_v < 9.0f)
    {
        return FS_GATE_TEST_ABORT_VIN_LOW;
    }
    if (vin_v > 13.5f)
    {
        return FS_GATE_TEST_ABORT_VIN_HIGH;
    }
    return FS_GATE_TEST_ABORT_NONE;
}

fs_gate_test_abort_cause_t fs_gate_test_confirm_abort_cause(
    fs_gate_test_t *gate_test,
    fs_gate_test_abort_cause_t cause)
{
    const bool vin_excursion =
        (cause == FS_GATE_TEST_ABORT_VIN_LOW) ||
        (cause == FS_GATE_TEST_ABORT_VIN_HIGH);

    if (gate_test == NULL)
    {
        return FS_GATE_TEST_ABORT_ADC_ERROR;
    }

    if (!vin_excursion)
    {
        gate_test->vin_pending_abort_cause = FS_GATE_TEST_ABORT_NONE;
        gate_test->vin_abort_count = 0U;
        return cause;
    }

    if (gate_test->vin_pending_abort_cause != cause)
    {
        gate_test->vin_pending_abort_cause = cause;
        gate_test->vin_abort_count = 1U;
    }
    else if (gate_test->vin_abort_count <
             FS_GATE_TEST_VIN_CONFIRM_SAMPLES)
    {
        gate_test->vin_abort_count++;
    }

    if (gate_test->vin_abort_count >=
        FS_GATE_TEST_VIN_CONFIRM_SAMPLES)
    {
        return cause;
    }
    return FS_GATE_TEST_ABORT_NONE;
}

const char *fs_gate_test_abort_cause_name(
    fs_gate_test_abort_cause_t cause)
{
    switch (cause)
    {
    case FS_GATE_TEST_ABORT_VIN_LOW:
        return "VIN_LOW";
    case FS_GATE_TEST_ABORT_VIN_HIGH:
        return "VIN_HIGH";
    case FS_GATE_TEST_ABORT_VOUT_LOW:
        return "VOUT_LOW";
    case FS_GATE_TEST_ABORT_VOUT_HIGH:
        return "VOUT_HIGH";
    case FS_GATE_TEST_ABORT_HARDWARE_FAULT:
        return "HARDWARE";
    case FS_GATE_TEST_ABORT_ADC_ERROR:
        return "ADC";
    case FS_GATE_TEST_ABORT_DEADLINE:
        return "DEADLINE";
    case FS_GATE_TEST_ABORT_OVERCURRENT:
        return "OVERCURRENT";
    case FS_GATE_TEST_ABORT_NONE:
    default:
        return "NONE";
    }
}
