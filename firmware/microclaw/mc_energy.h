/* Local RTT experiments only. Keep IP and TLS sessions alive. */
extern int RM_PMGR_W_dpm_is_enabled(void);
extern bool twt_setup_req_valid(struct twt_setup_req *req);
extern uint32_t lmac_cmd_get_rwnx_sleep_cnt(void);
extern uint32_t lmac_cmd_get_rwnx_total_sleep_time(void);
extern uint32_t lmac_cmd_get_rwnx_total_wake_time(void);

volatile bool mc_eco;
static volatile bool ps_requested;
static volatile bool radio_failed;
static volatile bool twt_active;
static volatile bool twt_pending;
static bool twt_registered;

static void mc_twt_event(WIFIEvent_t *e)
{
    if ((int)e->xEventType!=eWiFiEventExtTWT) return;
    unsigned code=((WIFIEventExt_t *)e)->xInfo.xTWT.xEvent;
    static const char *const events[]={
        [WIFI_TWT_EVENT_SESSION_SUCCESS]="established",
        [WIFI_TWT_EVENT_AP_REJECTED]="rejected",
        [WIFI_TWT_EVENT_AP_RESPONSE_PARAM_NOT_MATCHED]="params mismatch",
        [WIFI_TWT_EVENT_TEARDOWN_SUCCESS]="stopped",
        [WIFI_TWT_EVENT_AP_TEARDOWN_SUCCESS]="AP stopped",
        [WIFI_TWT_EVENT_MAX_RETRIES_REACHED]="retry limit",
        [WIFI_TWT_EVENT_AP_NO_SUPPORT]="AP unsupported",
        [WIFI_TWT_EVENT_TWT_REQ_ABORT]="aborted"
    };
    if (code==WIFI_TWT_EVENT_SESSION_SUCCESS) twt_active=true;
    if (code==WIFI_TWT_EVENT_TEARDOWN_SUCCESS || code==WIFI_TWT_EVENT_AP_TEARDOWN_SUCCESS)
        twt_active=false;
    twt_pending=false;
    SEGGER_RTT_printf(0,"[TWT] event=%u %s\r\n",code,code<WIFI_TWT_EVENT_MAX?events[code]:"unknown");
}

void mc_energy(const char *cmd);
void mc_energy(const char *cmd)
{
    static struct twt_setup_req setup;
    static struct twt_teardown_req stop;
    bool ps;
    if ((!online && strcmp(cmd,"ps off")) || WIFI_GetPsMode(&ps)!=eWiFiSuccess) {
        SEGGER_RTT_WriteString(0,"[ECO] station unavailable\r\n");
        return;
    }
    if (!strcmp(cmd,"eco on") || !strcmp(cmd,"eco off")) {
        mc_eco=!strcmp(cmd,"eco on");
    } else if (!strcmp(cmd,"ps on") || !strcmp(cmd,"ps off")) {
        bool enable=!strcmp(cmd,"ps on");
        if (enable && (twt_active || twt_pending || RM_PMGR_W_dpm_is_enabled())) {
            SEGGER_RTT_WriteString(0,"[ECO] stop TWT first or check DPM\r\n");
            return;
        }
        if (enable && !ps && WIFI_SetListenInterval(1)!=eWiFiSuccess) {
            SEGGER_RTT_WriteString(0,"[ECO] listen interval rejected\r\n");
            return;
        }
        if (ps!=enable && (WIFI_SetPsMode(enable)!=eWiFiSuccess ||
            WIFI_GetPsMode(&ps)!=eWiFiSuccess || ps!=enable)) {
            SEGGER_RTT_WriteString(0,"[ECO] Wi-Fi PS switch failed\r\n");
            return;
        }
        ps_requested=enable;
    } else if (!strcmp(cmd,"twt on") && !twt_active && !twt_pending) {
        if (ps) {
            SEGGER_RTT_WriteString(0,"[TWT] stop PS first\r\n");
            return;
        }
        if (!twt_registered)
            twt_registered=WIFI_RegisterEvent((WIFIEventType_t)eWiFiEventExtTWT,mc_twt_event)==eWiFiSuccess;
        setup=(struct twt_setup_req){.vif_idx=0,.setup_type=1};
        setup.conf.wake_int_mantissa=1600;
        setup.conf.wake_int_exp=7;
        setup.conf.min_twt_wake_dur=32;
        setup.conf.wake_dur_unit=1;
        setup.conf.flow_type=1;
        if (!twt_registered || !twt_setup_req_valid(&setup)) {
            SEGGER_RTT_printf(0,"[TWT] unavailable registered=%u\r\n",twt_registered);
            return;
        }
        twt_pending=true;
        if (WIFI_TwtSetup(&setup)!=eWiFiSuccess) {
            twt_pending=false;
            SEGGER_RTT_WriteString(0,"[TWT] request failed\r\n");
        }
    } else if (!strcmp(cmd,"twt off") && (twt_active || twt_pending)) {
        stop=(struct twt_teardown_req){.all_twt=1};
        if (WIFI_TwtTeardown(&stop)!=eWiFiSuccess)
            SEGGER_RTT_WriteString(0,"[TWT] teardown failed\r\n");
    }
    SEGGER_RTT_printf(0,"[ECO] doze=%u sleep=%u wake=%u\r\n",
        lmac_cmd_get_rwnx_sleep_cnt(),lmac_cmd_get_rwnx_total_sleep_time(),lmac_cmd_get_rwnx_total_wake_time());
    SEGGER_RTT_printf(0,"[ECO] eco=%u ps=%u tickless=%u dpm=%u twt=%u pending=%u\r\n",
        mc_eco,ps,configUSE_TICKLESS_IDLE,RM_PMGR_W_dpm_is_enabled(),twt_active,twt_pending);
}

/* Only the console task changes radio settings. */
void mc_radio_watch(void);
void mc_radio_watch(void)
{
    if (!radio_failed) return;
    radio_failed=false;
    if (ps_requested) {
        SEGGER_RTT_WriteString(0,"[ECO] link error, restoring Wi-Fi active mode\r\n");
        mc_energy("ps off");
    }
    if (twt_active || twt_pending) mc_energy("twt off");
}
