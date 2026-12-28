#ifndef MC_CORE_H
#define MC_CORE_H

#include <stddef.h>
#include <stdint.h>

#define MICROCLAW_VERSION "0.1.0-alpha"

typedef struct {
    const char *platform_name;
    uint32_t clock_hz;
    uint32_t (*uptime_ms)(void);
    uint32_t (*cpu_cycles)(void);
    uint32_t (*heap_free_bytes)(void);
    uint32_t (*heap_min_ever_bytes)(void);
    uint32_t (*task_stack_free_bytes)(void);
    const char *network_status; /* optional; NULL for offline firmware */
} mc_platform_t;

void mc_core_init(const mc_platform_t *platform);
int mc_core_handle(const char *line, char *out, size_t out_cap);
int mc_core_selftest(char *out, size_t out_cap);
int mc_tools_register(const mc_platform_t *platform);
int mc_tools_list(char *out, size_t cap);
int mc_tools_run(const char *line, char *out, size_t cap);
void microclaw_task_entry(void *pvParameters);
void mc_net_console_run(void *pvParameters);

extern volatile uint32_t g_mc_commands;
extern volatile uint32_t g_mc_errors;
extern volatile uint32_t g_mc_tool_calls;

#endif
