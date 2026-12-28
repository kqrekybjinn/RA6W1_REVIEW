#include "fs_control.h"

/* This module is host-testable and must not access MCU registers directly. */
#include <math.h>
#include <stddef.h>
#include <string.h>

static float clampf(float value, float low, float high)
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

static bool measurements_valid(const fs_control_t *control, const fs_control_input_t *input)
{
    return isfinite(input->vin_v) && isfinite(input->vout_v) &&
           (input->iin_valid ? (isfinite(input->iin_a) && isfinite(input->iout_a)) :
            (control->cfg.voltage_only && input->current_raw_checked));
}

static void set_outputs_off(fs_control_t *control)
{
    control->out.outputs_enabled = false;
    control->out.mode = FS_MODE_OFF;
    control->out.left_leg_command = 0.0f;
    control->out.right_leg_command = 0.0f;
    control->out.requested_ratio = 0.0f;
    control->out.input_current_limiting = false;
    control->out.input_current_ratio_ceiling =
        1.0f / fmaxf(control->cfg.pwm_duty_min, 0.001f);
}

static void latch_fault(fs_control_t *control, uint32_t fault)
{
    control->out.fault_latched |= fault;
    control->out.state = FS_STATE_FAULT;
    control->voltage_integrator = 0.0f;
    set_outputs_off(control);
}

static uint32_t immediate_faults(const fs_control_t *control,
                                 const fs_control_input_t *input)
{
    uint32_t fault = FS_FAULT_NONE;

    if (!measurements_valid(control, input))
    {
        fault |= FS_FAULT_SENSOR;
    }
    if (input->hardware_fault_active)
    {
        fault |= FS_FAULT_HARDWARE;
    }
    if (input->vout_v > control->cfg.vout_max_v)
    {
        fault |= FS_FAULT_OUTPUT_OV;
    }
    if (input->iin_valid && fabsf(input->iin_a) > control->cfg.iin_trip_a)
    {
        fault |= FS_FAULT_INPUT_OC;
    }
    if (input->iin_valid && fabsf(input->iout_a) > control->cfg.iout_trip_a)
    {
        fault |= FS_FAULT_OUTPUT_OC;
    }

    return fault;
}

static uint32_t input_voltage_fault(fs_control_t *control,
                                    const fs_control_input_t *input)
{
    uint32_t fault = FS_FAULT_NONE;
    bool invalid = false;

    if (input->vin_v < control->cfg.vin_run_min_v)
    {
        invalid = true;
        fault = FS_FAULT_INPUT_UV;
    }
    else if (input->vin_v > control->cfg.vin_max_v)
    {
        invalid = true;
        fault = FS_FAULT_INPUT_OV;
    }

    if (!invalid)
    {
        control->input_fault_count = 0U;
        return FS_FAULT_NONE;
    }

    if (control->input_fault_count < UINT32_MAX)
    {
        control->input_fault_count++;
    }

    if (control->input_fault_count >=
        control->cfg.input_fault_debounce_ticks)
    {
        return fault;
    }
    return FS_FAULT_NONE;
}

static bool precheck_ok(const fs_control_t *control,
                        const fs_control_input_t *input)
{
    return measurements_valid(control, input) &&
           input->calibration_valid &&
           !input->hardware_fault_active &&
           input->vin_v >= control->cfg.vin_start_min_v &&
           input->vin_v <= control->cfg.vin_max_v &&
           input->vout_v <= control->cfg.vout_max_v &&
           (!input->iin_valid || (fabsf(input->iin_a) < control->cfg.iin_limit_a &&
                                  fabsf(input->iout_a) < control->cfg.iout_limit_a));
}

float fs_control_voltage_ratio(fs_control_t *control, float vin_v, float vout_v)
{
    const float dt = 1.0f / control->cfg.control_hz;
    const float vin = fmaxf(vin_v, 0.1f);
    const float error_v = control->out.vout_reference_v - vout_v;

    control->voltage_integrator +=
        control->cfg.voltage_ki * error_v * dt;
    control->voltage_integrator =
        clampf(control->voltage_integrator, -0.35f, 0.35f);

    return (control->out.vout_reference_v / vin) +
           (control->cfg.voltage_kp * error_v) +
           control->voltage_integrator;
}

static float apply_current_limits(fs_control_t *control,
                                  const fs_control_input_t *input, float ratio)
{
    const float dt = 1.0f / control->cfg.control_hz;

    if (fabsf(input->iin_a) > control->cfg.iin_limit_a)
    {
        const float overcurrent_a =
            fabsf(input->iin_a) - control->cfg.iin_limit_a;

        if (!control->out.input_current_limiting)
        {
            control->out.input_current_limiting = true;
            control->out.input_current_ratio_ceiling =
                clampf(ratio,
                       control->cfg.pwm_duty_min,
                       1.0f / control->cfg.pwm_duty_min);
        }
        control->out.input_current_ratio_ceiling -=
            control->cfg.input_limit_attack_per_s *
            overcurrent_a * dt;
        control->out.input_current_ratio_ceiling =
            clampf(control->out.input_current_ratio_ceiling,
                   control->cfg.pwm_duty_min,
                   1.0f / control->cfg.pwm_duty_min);
    }
    else if (control->out.input_current_limiting &&
             (fabsf(input->iin_a) <
              (control->cfg.iin_limit_a -
               control->cfg.input_limit_hysteresis_a)))
    {
        control->out.input_current_ratio_ceiling +=
            control->cfg.input_limit_release_per_s * dt;
        if (control->out.input_current_ratio_ceiling >= ratio)
        {
            control->out.input_current_limiting = false;
            control->out.input_current_ratio_ceiling =
                1.0f / control->cfg.pwm_duty_min;
        }
    }
    if (fabsf(input->iout_a) > control->cfg.iout_limit_a)
    {
        ratio -= control->cfg.current_foldback_gain *
                 (fabsf(input->iout_a) - control->cfg.iout_limit_a);
    }

    if (control->out.input_current_limiting)
    {
        ratio = fminf(ratio,
                      control->out.input_current_ratio_ceiling);
    }

    return ratio;
}

static void update_modulation(fs_control_t *control,
                              const fs_control_input_t *input)
{
    float ratio = fs_control_voltage_ratio(control, input->vin_v, input->vout_v);
    if (!control->cfg.voltage_only)
    {
        ratio = apply_current_limits(control, input, ratio);
    }
    fs_control_modulate(&control->cfg, ratio, &control->out);
    control->out.outputs_enabled = true;
}

void fs_control_modulate(const fs_control_config_t *cfg, float ratio, fs_control_output_t *out)
{
    const float high = cfg->pwm_duty_max;
    /* Preserve sub-minimum requests for pulse-density control. Individual
     * leg commands below still respect the minimum physical pulse width. */
    ratio = clampf(ratio, 0.0f, 1.0f / cfg->pwm_duty_min);
    out->requested_ratio = ratio;
    out->mode = ratio <= cfg->transition_low_ratio ? FS_MODE_BUCK :
                ratio >= cfg->transition_high_ratio ? FS_MODE_BOOST : FS_MODE_TRANSITION;
    out->left_leg_command = ratio <= 1.0f ? clampf(ratio * high, cfg->pwm_duty_min, high) : high;
    out->right_leg_command = ratio <= 1.0f ? high : clampf(high / ratio, cfg->pwm_duty_min, high);
}

void fs_control_config_default(fs_control_config_t *cfg)
{
    if (cfg == NULL)
    {
        return;
    }

    cfg->control_hz = 25000.0f;
    cfg->vout_target_v = 12.0f;
    cfg->vin_start_min_v = 5.0f;
    cfg->vin_run_min_v = 4.5f;
    cfg->vin_max_v = 60.0f;
    cfg->vout_max_v = 55.0f;
    cfg->iin_limit_a = 8.0f;
    cfg->iout_limit_a = 8.0f;
    cfg->iin_trip_a = 12.0f;
    cfg->iout_trip_a = 12.0f;
    cfg->voltage_kp = 0.015f;
    cfg->voltage_ki = 4.0f;
    cfg->current_foldback_gain = 0.025f;
    cfg->input_limit_hysteresis_a = 0.05f;
    cfg->input_limit_attack_per_s = 20.0f;
    cfg->input_limit_release_per_s = 0.5f;
    cfg->pwm_duty_min = 0.05f;
    /*
     * EG3112 uses a bootstrap high-side supply.  Both legs share this
     * common-mode ceiling so every PWM period ends with a guaranteed
     * low-side refresh interval while preserving Vout/Vin = Dleft/Dright.
     */
    cfg->pwm_duty_max = 0.88f;
    cfg->transition_low_ratio = 0.95f;
    cfg->transition_high_ratio = 1.05f;
    cfg->softstart_v_per_s = 12.0f;
    cfg->precheck_ticks = 250U;
    cfg->input_fault_debounce_ticks = 50U;
    cfg->voltage_only = false;
}

void fs_control_init(fs_control_t *control,
                     const fs_control_config_t *cfg)
{
    if ((control == NULL) || (cfg == NULL))
    {
        return;
    }

    memset(control, 0, sizeof(*control));
    control->cfg = *cfg;
    control->out.state = FS_STATE_DISABLED;
    set_outputs_off(control);
}

const fs_control_output_t *fs_control_step(fs_control_t *control,
                                           const fs_control_input_t *input)
{
    uint32_t fault;

    if ((control == NULL) || (input == NULL))
    {
        return NULL;
    }

    if (control->out.state == FS_STATE_FAULT)
    {
        set_outputs_off(control);
        if (!input->enable_request && input->clear_fault_request &&
            input->calibration_valid &&
            immediate_faults(control, input) == FS_FAULT_NONE)
        {
            control->out.fault_latched = FS_FAULT_NONE;
            control->out.state = FS_STATE_DISABLED;
            control->input_fault_count = 0U;
        }
        return &control->out;
    }

    if (!input->enable_request)
    {
        control->out.state = FS_STATE_DISABLED;
        control->out.vout_reference_v = 0.0f;
        control->voltage_integrator = 0.0f;
        control->precheck_count = 0U;
        control->input_fault_count = 0U;
        set_outputs_off(control);
        return &control->out;
    }

    if (!input->calibration_valid)
    {
        latch_fault(control, FS_FAULT_CALIBRATION);
        return &control->out;
    }

    fault = immediate_faults(control, input);
    if (fault != FS_FAULT_NONE)
    {
        latch_fault(control, fault);
        return &control->out;
    }

    if ((control->out.state == FS_STATE_SOFTSTART) ||
        (control->out.state == FS_STATE_RUN))
    {
        fault = input_voltage_fault(control, input);
        if (fault != FS_FAULT_NONE)
        {
            latch_fault(control, fault);
            return &control->out;
        }
    }

    switch (control->out.state)
    {
        case FS_STATE_DISABLED:
            if (!precheck_ok(control, input))
            {
                set_outputs_off(control);
                break;
            }
            control->out.state = FS_STATE_PRECHECK;
            control->precheck_count = 0U;
            set_outputs_off(control);
            break;

        case FS_STATE_PRECHECK:
            if (!precheck_ok(control, input))
            {
                control->out.state = FS_STATE_DISABLED;
                control->precheck_count = 0U;
                set_outputs_off(control);
                break;
            }
            if (control->precheck_count < UINT32_MAX)
            {
                control->precheck_count++;
            }
            if (control->precheck_count >= control->cfg.precheck_ticks)
            {
                control->out.state = FS_STATE_SOFTSTART;
                control->out.vout_reference_v =
                    clampf(input->vout_v,
                           0.0f,
                           control->cfg.vout_target_v);
                control->voltage_integrator = 0.0f;
                update_modulation(control, input);
            }
            break;

        case FS_STATE_SOFTSTART:
        {
            const float increment =
                control->cfg.softstart_v_per_s /
                control->cfg.control_hz;
            control->out.vout_reference_v += increment;
            if (control->out.vout_reference_v >=
                control->cfg.vout_target_v)
            {
                control->out.vout_reference_v =
                    control->cfg.vout_target_v;
                control->out.state = FS_STATE_RUN;
            }
            update_modulation(control, input);
            break;
        }

        case FS_STATE_RUN:
            control->out.vout_reference_v =
                control->cfg.vout_target_v;
            update_modulation(control, input);
            break;

        case FS_STATE_FAULT:
        default:
            latch_fault(control, FS_FAULT_SENSOR);
            break;
    }

    return &control->out;
}

const char *fs_control_state_name(fs_state_t state)
{
    switch (state)
    {
        case FS_STATE_DISABLED:
            return "DISABLED";
        case FS_STATE_PRECHECK:
            return "PRECHECK";
        case FS_STATE_SOFTSTART:
            return "SOFTSTART";
        case FS_STATE_RUN:
            return "RUN";
        case FS_STATE_FAULT:
            return "FAULT";
        default:
            return "UNKNOWN";
    }
}

const char *fs_control_mode_name(fs_mode_t mode)
{
    switch (mode)
    {
        case FS_MODE_OFF:
            return "OFF";
        case FS_MODE_BUCK:
            return "BUCK";
        case FS_MODE_TRANSITION:
            return "TRANSITION";
        case FS_MODE_BOOST:
            return "BOOST";
        default:
            return "UNKNOWN";
    }
}
