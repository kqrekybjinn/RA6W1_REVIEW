/* Bare EK only. J203 9--11 and 13--15. Never connect a driver during this test. */
static void pwm_loopback(void)
{
    TIMER_Type *const timers[] = {TIMER, (TIMER_Type *)TIMER2_BASE, (TIMER_Type *)TIMER3_BASE,
                                  (TIMER_Type *)TIMER4_BASE, (TIMER_Type *)TIMER5_BASE};
    if (NVIC_GetEnableIRQ(CAPTIMER_IRQn) || NVIC_GetPendingIRQ(CAPTIMER_IRQn)) {
        mc_write("[LOOP] capture IRQ busy\r\n");
        return;
    }
    for (unsigned i=0; i<32; i++) {
        unsigned mode = R32(GPIO_BASE+0x24+4*i);
        unsigned pid = mode & 127;
        if ((pid>=38 && pid<=42) || (i>=24 && i<=27 && mode!=0x2200)) {
            mc_write("[LOOP] pins busy\r\n");
            return;
        }
    }
    for (unsigned i=0; i<5; i++) {
        TIMER_Type *t = timers[i];
        if (t->TIMER_CTRL_REG || t->TIMER_SETTINGS_REG || t->TIMER_PRE_SETTINGS_REG ||
            t->TIMER_PWM_CTRL_REG || ((i==0 || i==4) && t->TIMER_PWM_SYNC_REG)) {
            mc_write("[LOOP] timer busy\r\n");
            return;
        }
    }
    if (TIMER5->TIMER5_GPIO1_CONF_REG || TIMER5->TIMER5_GPIO2_CONF_REG ||
        TIMER5->TIMER5_GPIO3_CONF_REG || TIMER5->TIMER5_GPIO4_CONF_REG) {
        mc_write("[LOOP] capture busy\r\n");
        return;
    }
    unsigned frozen = CRG_TOP->SET_FREEZE_REG & 0x3e;
    CRG_TOP->RESET_FREEZE_REG = frozen;
    TIMER5->TIMER5_CTRL_REG = 0x80; /* Select DIVN before enabling clock. */
    TIMER5->TIMER5_CTRL_REG = 0x1d0; /* Free running, IN1 rising, IN2 falling. */
    const unsigned hz = R_FSP_SystemClockHzGet(FSP_PRIV_CLOCK_TIMER5);
    if (hz != 40000000) {
        TIMER5->TIMER5_CTRL_REG=0;
        CRG_TOP->SET_FREEZE_REG=frozen;
        SEGGER_RTT_printf(0,"[LOOP] unexpected clock %u\r\n",hz);
        return;
    }
    TIMER5->TIMER5_SETTINGS_REG = UINT32_MAX;
    R_BSP_SoftwareDelay(2,BSP_DELAY_UNITS_MICROSECONDS);
    TIMER5->TIMER5_CTRL_REG = 0x1d1;
    unsigned passed=0;
    for (unsigned i=0; i<4; i++) {
        TIMER_Type *t = timers[i];
        volatile uint32_t *mode = &R32(GPIO_BASE+0x84+4*i);
        unsigned rx = i^1u;
        TIMER5->TIMER5_GPIO1_CONF_REG = 25+rx;
        TIMER5->TIMER5_GPIO2_CONF_REG = 25+rx;
        TIMER5->TIMER5_GPIO3_CONF_REG = 25+i; /* Local pad activity, not the pass criterion. */
        t->TIMER_CTRL_REG = 0x80;
        t->TIMER_CTRL_REG = 0x1c0;
        t->TIMER_SETTINGS_REG = UINT32_MAX;
        for (unsigned k=0; k<4; k++) {
            unsigned period = k ? 400u : 4000u;
            unsigned high = period*(k ? k : 1u)/4;
            unsigned n=0, gaps=0, bad=0, pmin=UINT32_MAX, pmax=0, hmin=UINT32_MAX, hmax=0;
            t->TIMER_PWM_CTRL_REG = (period-1) | (high<<16);
            t->TIMER_CTRL_REG = 0x1c1;
            R_BSP_SoftwareDelay(5,BSP_DELAY_UNITS_MICROSECONDS);
            unsigned local = TIMER5->TIMER5_CAPTURE_GPIO3_REG;
            *mode = 0x2300u | (38+i);
            unsigned start = ra_cycles();
            unsigned last = TIMER5->TIMER5_CAPTURE_GPIO1_REG;
            bool first=true;
            /* Bound both the output burst and the polling work. No IRQ masking. */
            for (unsigned poll=0; poll<100000 && ra_cycles()-start<SystemCoreClock/200; poll++) {
                unsigned rise=TIMER5->TIMER5_CAPTURE_GPIO1_REG;
                if (rise==last) continue;
                unsigned fall=TIMER5->TIMER5_CAPTURE_GPIO2_REG;
                unsigned p=rise-last, h=fall-last;
                last=rise;
                if (first) { first=false; continue; }
                if (p>period+1 && p%period==0) { gaps++; continue; }
                if (h>=p) { gaps++; continue; }
                if (p<pmin) pmin=p;
                if (p>pmax) pmax=p;
                if (h<hmin) hmin=h;
                if (h>hmax) hmax=h;
                if (p<period-1 || p>period+1 || h<high-1 || h>high+1) bad++;
                if (++n==32) break;
            }
            *mode = 0x2200; /* Release output before the other endpoint can drive. */
            t->TIMER_PWM_CTRL_REG = 0;
            t->TIMER_CTRL_REG = 0x1c0;
            R_BSP_SoftwareDelay(10,BSP_DELAY_UNITS_MICROSECONDS);
            unsigned quiet=TIMER5->TIMER5_CAPTURE_GPIO1_REG;
            R_BSP_SoftwareDelay(220,BSP_DELAY_UNITS_MICROSECONDS);
            bool idle=quiet==TIMER5->TIMER5_CAPTURE_GPIO1_REG && !(GPIO->P1_DATA_REG & (3u<<(10+(i&2u))));
            if (n==32 && !bad && idle) passed++;
            SEGGER_RTT_printf(0,"[LOOP] tx=%u rx=%u target=%u/%u n=%u gap=%u bad=%u pad=%u idle=%u\r\n",
                9+2*i,9+2*rx,period,high,n,gaps,bad,local!=TIMER5->TIMER5_CAPTURE_GPIO3_REG,idle);
            if (n) SEGGER_RTT_printf(0,"[LOOP] period=%u..%u high=%u..%u\r\n",pmin,pmax,hmin,hmax);
        }
        t->TIMER_SETTINGS_REG=0;
        t->TIMER_CTRL_REG=0;
    }
    TIMER5->TIMER5_CTRL_REG=0x1d0;
    TIMER5->TIMER5_GPIO1_CONF_REG=0;
    TIMER5->TIMER5_GPIO2_CONF_REG=0;
    TIMER5->TIMER5_GPIO3_CONF_REG=0;
    TIMER5->TIMER5_CLEAR_GPIO_EVENT_REG=15;
    TIMER5->TIMER5_SETTINGS_REG=0;
    TIMER5->TIMER5_CTRL_REG=0;
    CRG_TOP->SET_FREEZE_REG=frozen;
    SEGGER_RTT_printf(0,"[LOOP] passed=%u/16 hz=%u\r\n",passed,hz);
}
