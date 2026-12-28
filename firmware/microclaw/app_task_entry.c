/***********************************************************************************************************************
 * File Name    : app_task_entry.c
 * Description  : Handles Wi-Fi connection and TWT configurations.
 **********************************************************************************************************************/
/***********************************************************************************************************************
 * Copyright (c) 2020 - 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: BSD-3-Clause
 ***********************************************************************************************************************/

#include "app_task.h"
#include "rm_wifi.h"
#include "SEGGER_RTT.h"
void microclaw_net_start(void);
void mc_net_console_run(void *pvParameters);

#if CFG_CLI
 #include "rm_cli_w.h"
#endif

#if CFG_WIFI && defined(__SUPPORT_FACTORY_RESET_BTN__)
 #include "rm_wifi_user_app_gpio_handle.h"
#endif

/* Function prototypes */
void wifi_normal_scan_example(void);
static WIFIReturnCode_t wifi_init(void);
void print_ep_info_banner(void);

/***********************************************************************************************************************
 * Function Name: wifi_init
 * Description  : Initializes Wi-Fi module and PMGR (if enabled).
 * Arguments    : None
 * Return Value : None
 ***********************************************************************************************************************/
static WIFIReturnCode_t wifi_init(void)
{
#if CFG_WIFI
 #if WIFI_CFG_WATCHDOG_SERVICE_ENABLE
    g_wifi_cfg.p_watchdog_service->p_api->open(g_wifi_cfg.p_watchdog_service->p_ctrl,
                                               g_wifi_cfg.p_watchdog_service->p_cfg);
 #else
    g_wifi_cfg.p_watchdog_service->p_cfg->p_wdt->p_api->open(
        g_wifi_cfg.p_watchdog_service->p_cfg->p_wdt->p_ctrl,
        g_wifi_cfg.p_watchdog_service->p_cfg->p_wdt->p_cfg);

    R_WDOG_W_Freeze(g_wifi_cfg.p_watchdog_service->p_cfg->p_wdt->p_ctrl, true);
    R_WDOG_W_TimeoutSet(g_wifi_cfg.p_watchdog_service->p_cfg->p_wdt->p_ctrl,
                        dg_configWDOG_IDLE_RESET_VALUE);

    g_wifi_cfg.p_watchdog_service->p_cfg->p_wdt->p_api->refresh(
        g_wifi_cfg.p_watchdog_service->p_cfg->p_wdt->p_ctrl);
 #endif

 #if CFG_PMGR
  #if TC_WIFI_ON_DPM
    fsp_err_t err;
    /* PMGR should be opened once globally */
    err = g_pmgr_w_ins.p_api->open(&g_pmgr_w_ctrl, &g_pmgr_w_cfg);
    assert(FSP_SUCCESS == err);

    RM_PMGR_W_dpm_job_name_set("my_main", 0);
    RM_PMGR_W_set_wake_source(g_pmgr_w_ins.p_ctrl, PMGR_WAKE_SOURCE_WIFI);
    g_pmgr_w_ins.p_api->add_sleep_constraint(g_pmgr_w_ins.p_ctrl,
                                             PMGR_CONSTRAINT_POWER_RETENTION);
  #endif
 #endif /* CFG_PMGR */

    RM_WIFI_mbedtls_setup_psa_crypto();
    fsp_err_t storage = RM_MAP_PERSISTANT_W_Open(&g_map_persistant_w_ctrl);
    if (storage != FSP_SUCCESS) {
        SEGGER_RTT_printf(0, "[BOOT] storage open failed rc=%d\r\n", (int)storage);
        return eWiFiFailure;
    }
    SEGGER_RTT_WriteString(0, "[BOOT] storage ready, starting radio\r\n");
    return WIFI_On();
#endif /* CFG_WIFI */
}

/***********************************************************************************************************************
 * Function Name: app_task_entry
 * Description  : Application main task entry function.
 * Arguments    : pvParameters - task parameter (unused)
 * Return Value : None
 ***********************************************************************************************************************/
void app_task_entry(void *pvParameters)
{
    FSP_PARAMETER_NOT_USED(pvParameters);

#ifdef MC_POWER_PINS
    /* JP9/JP10 removed. Stop driving the boot UART TX before waiting for Wi-Fi.
     * Reserve the GPADC pads as inputs without pulls. Keep ADC switches open. */
    GPIO->P0_RESET_DATA_REG = 1u << 1;
    GPIO->P0_01_MODE_REG = GPIO_W_CFG_PORT_DIRECTION_OUTPUT | GPIO_W_CFG_DRV_8mA | GPIO_W_CFG_SLW_SLOW;
    const uint32_t input = GPIO_W_CFG_PORT_DIRECTION_INPUT | GPIO_W_CFG_DRV_8mA | GPIO_W_CFG_SLW_SLOW;
    GPIO->P0_04_MODE_REG = input;
    GPIO->P0_05_MODE_REG = input;
    GPIO->P0_06_MODE_REG = input;
    GPIO->P0_07_MODE_REG = input;
    GPIO->P1_RESET_DATA_REG = 15u << 10;
    GPIO->P1_10_MODE_REG = GPIO->P1_11_MODE_REG = 0x2200u;
    GPIO->P1_12_MODE_REG = GPIO->P1_13_MODE_REG = 0x2200u;
#ifdef MC_VTEST
    SEGGER_RTT_WriteString(0, "[PINS] power_bb output=off protection=adc current_cal=optional\r\n");
#else
    SEGGER_RTT_WriteString(0, "[PINS] power_pins RES=J201-2 LED=J201-4 U16=disconnect\r\n");
#endif
#endif

    SEGGER_RTT_WriteString(0, "[BOOT] before wifi_init\r\n");
    if (wifi_init() != eWiFiSuccess) {
        SEGGER_RTT_WriteString(0, "[BOOT] wifi_init failed\r\n");
        mc_net_console_run(NULL);
        return;
    }
    SEGGER_RTT_WriteString(0, "[BOOT] WIFI_On OK\r\n");

#if CFG_WIFI
 #if defined(__SUPPORT_FACTORY_RESET_BTN__)
    rm_wifi_app_gpio_handle_create_event();
    rm_wifi_app_gpio_handle_task_start();
 #endif

 #if CFG_PMGR
  #if TC_WIFI_ON_DPM
    g_pmgr_w_ins.p_api->remove_sleep_constraint(g_pmgr_w_ins.p_ctrl,
                                                PMGR_CONSTRAINT_POWER_RAM);
  #endif
 #endif
#endif /* CFG_WIFI */

#if CFG_CLI
 #if defined(__SUPPORT_APP_CONSOLE_INPUT__)
 #endif

    cli_open();

#endif /* CFG_CLI */

    SEGGER_RTT_WriteString(0, "[BOOT] PSA and services ready\r\n");
    microclaw_net_start();
    mc_net_console_run(NULL);
}
