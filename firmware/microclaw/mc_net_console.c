/* MicroClaw RA-W board port: FreeRTOS time/heap/stack + Cortex-M33 DWT + RTT. */
#include "mc_core.h"
#include <stdbool.h>
#include <stdlib.h>
bool mc_request_https(uint32_t utc, bool deepseek);
extern volatile bool mc_status_requested;
extern volatile bool mc_eco;
void mc_energy(const char *cmd);
void mc_radio_watch(void);
bool mc_request_reconnect(void);
void mc_check_button(void);
void mc_request_setup(void);
const char *mc_network_status(void);
#include "FreeRTOS.h"
#include "task.h"
#include "portable.h"
#include "SEGGER_RTT.h"
#ifndef MC_PWM_LOOPBACK
#include "common_data.h"
#endif
#include <stdio.h>
#include <string.h>

#define R32(a) (*(volatile uint32_t *)(a))
extern uint32_t SystemCoreClock;

static uint32_t ra_uptime_ms(void)
{
    return (uint32_t)(((uint64_t)xTaskGetTickCount() * 1000U) / configTICK_RATE_HZ);
}
static uint32_t ra_cycles(void) { return R32(0xe0001004); }
static void mc_write(const char *s);
#include "mc_bench.h"
#ifdef MC_PWM_LOOPBACK
#include "pwm_loopback.h"
#endif
static uint32_t ra_heap_free(void) { return (uint32_t)xPortGetFreeHeapSize(); }
static uint32_t ra_heap_min(void) { return (uint32_t)xPortGetMinimumEverFreeHeapSize(); }
static uint32_t ra_stack_min(void) { return uxTaskGetStackHighWaterMark(NULL)*sizeof(StackType_t); }
static const mc_platform_t g_ra_platform = {
    "EK-RA6W1/R7SA6W1CE Cortex-M33 FreeRTOS + rm_wifi/lwIP/mbedTLS", 160000000U,
    ra_uptime_ms, ra_cycles, ra_heap_free, ra_heap_min, ra_stack_min,
    "llm=deepseek_status_only; feishu=board_wifi; gateway=not_configured"
};

static void mc_write(const char *s) { SEGGER_RTT_WriteString(0, s); }
#ifndef MC_PWM_LOOPBACK
#include "mc_oled.h"
#include "mc_mic.h"
#ifdef MC_VOICE
#include "mc_voice.h"
#endif
#endif
#if defined(MC_VTEST) || (defined(MC_POWER_PINS) && !defined(MC_VOICE))
#include "mc_bridge.h"
#endif
#ifdef MC_VTEST
#include "mc_vtest.h"
#endif

void mc_net_console_run(void *pvParameters)
{
    (void)pvParameters;
    static char reply[2048];
    static char line[128];
    unsigned char rx[64];
    size_t len = 0;

    /* DWT software lock and cycle counter, as verified in the RA6W1 AI target work. */
    R32(0xe0001fb0) = 0xc5acce55U;
    __asm volatile("dsb\n\tisb" ::: "memory");
    R32(0xe000edfc) |= (1u << 24);
    R32(0xe0001000) |= 1u;
    __asm volatile("dsb\n\tisb" ::: "memory");

    mc_core_init(&g_ra_platform);
#ifdef MC_VOICE
    mc_voice_init();
#endif
    char hello[320];
    snprintf(hello, sizeof(hello),
             "\r\n=== MICROCLAW RA6W1 %s ===\r\n"
             "Type wifi for link state. Hold BTN2 for 3s or type wifi setup.\r\n"
             "DeepSeek + Feishu read-only. RTT channel 0: type help + LF.\r\n",
             MICROCLAW_VERSION);
    mc_write(hello);

    int n = mc_core_handle("selftest", reply, sizeof(reply));
    if (n > 0) mc_write(reply);
    mc_write("microclaw> ");

    for (;;) {
        mc_radio_watch();
        mc_check_button();
#ifdef MC_VTEST
        mc_supply_t preset;
        if (mc_cv_pending && supply_take_cv(&preset,&vt_generation)) {
            bool started=!SEGGER_RTT_HASDATA(0) && vt_run(5000,&preset);
            supply_end_cv(vt_generation,started);
            continue;
        }
#endif
#ifdef MC_VOICE
        mc_voice_button();
#endif
#ifndef MC_PWM_LOOPBACK
        mc_oled_poll(false);
#endif
        if (mc_status_requested) {
            mc_status_requested = false;
            mc_core_handle("status", reply, sizeof reply);
            mc_write(reply);
            mc_write(mc_network_status());
            mc_write("\r\nmicroclaw> ");
        }
        int got = (int)SEGGER_RTT_Read(0, rx, sizeof(rx));
        if (got <= 0) {
            vTaskDelay(pdMS_TO_TICKS(mc_eco ? 100 : 10));
            continue;
        }
        for (int i = 0; i < got; ++i) {
            char c = (char)rx[i];
            if (c == '\r' || c == '\n') {
                if (len == 0) continue;
                line[len] = '\0';
                len = 0;
                if (!strcmp(line,"eco") || !strcmp(line,"eco on") || !strcmp(line,"eco off") ||
                    !strcmp(line,"ps on") || !strcmp(line,"ps off") ||
                    !strcmp(line,"twt on") || !strcmp(line,"twt off")) { mc_energy(line); continue; }
                if (!strcmp(line,"bench")) { bench_timers(); bench_adc(BENCH_FIFO); bench_fault(); continue; }
#ifdef MC_VTEST
                if (!strncmp(line,"fsp ",4) || !strcmp(line,"bridge status")) {
                    vt_command(line);
                    continue;
                }
#endif
#ifdef MC_VOICE
                if (!strncmp(line,"voice ",6) || !strcmp(line,"voice")) {
                    mc_voice_command(line);
                    continue;
                }
#elif defined(MC_POWER_PINS) && !defined(MC_VTEST)
                if (!strcmp(line,"bridge status")) { bridge_status(); continue; }
                if (!strcmp(line,"bridge adc")) { bench_adc(BENCH_PADS); continue; }
                if (!strcmp(line,"bridge scope")) { bridge_scope(3300,false); continue; }
                if (!strcmp(line,"bridge trip")) { bridge_scope(3300,true); continue; }
                if (!strcmp(line,"bridge bb")) {
                    bool ok=bridge_scope(3000,false) && bridge_scope(12000,false) && bridge_scope(15000,false);
                    SEGGER_RTT_printf(0,"[BR] buckboost pass=%u\r\n",ok);
                    continue;
                }
#endif
#ifdef MC_PWM_LOOPBACK
                if (!strcmp(line,"pwm loopback")) { pwm_loopback(); continue; }
#else
                if (!strcmp(line,"oled")) { mc_oled_probe(); continue; }
                if (!strcmp(line,"mic")) { mc_mic_probe(); continue; }
#endif
                if (!strcmp(line,"dma")) { bench_adc(BENCH_DMA); continue; }
                if (!strcmp(line,"replay")) { bench_ann(); continue; }
                bool ds = !strncmp(line, "ds_status ", 10);
                if (ds || !strncmp(line, "https ", 6)) {
                    char *end;
                    unsigned long utc = strtoul(line + (ds ? 10 : 6), &end, 10);
                    if (*end || utc < 1704067200UL || utc > 2147483647UL)
                        mc_write("usage: https <UTC Unix seconds>\r\nmicroclaw> ");
                    else mc_write(mc_request_https(utc, ds) ? "https queued\r\nmicroclaw> " :
                                  "offline, busy or key missing\r\nmicroclaw> ");
                    continue;
                }
                if (strcmp(line, "wifi reconnect") == 0) {
                    mc_write(mc_request_reconnect() ? "reconnect requested\r\nmicroclaw> " :
                             "wifi is not online\r\nmicroclaw> ");
                    continue;
                }
                if (strcmp(line, "wifi setup") == 0) {
                    mc_request_setup();
                    mc_write("setup unavailable\r\nmicroclaw> ");
                    continue;
                }
                if (strcmp(line, "wifi") == 0) {
                    mc_write(mc_network_status());
                    mc_write("\r\nmicroclaw> ");
                    continue;
                }
                if (strcmp(line, "reboot") == 0) {
                    mc_write("MicroClaw: reboot command is intentionally not enabled.\r\nmicroclaw> ");
                    continue;
                }
                int w = mc_core_handle(line, reply, sizeof(reply));
                if (w > 0) mc_write(reply);
                else if (w < 0) mc_write("MicroClaw: output/command error\r\n");
                mc_write("microclaw> ");
            } else if (c >= 0x20 && c < 0x7f) {
                if (len + 1 < sizeof(line)) line[len++] = c;
            } else if (c == '\b' || c == 0x7f) {
                if (len > 0) --len;
            }
        }
    }
}
