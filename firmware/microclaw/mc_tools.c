#include "mc_core.h"
#include <stdio.h>
#include <string.h>

static const mc_platform_t *g_platform;

typedef int (*mc_tool_fn)(const char *args, char *out, size_t cap);
typedef struct {
    const char *name;
    const char *description;
    mc_tool_fn run;
} mc_tool_t;

static int tool_echo(const char *args, char *out, size_t cap)
{
    return snprintf(out, cap, "echo=%s\r\n", args && *args ? args : "(empty)");
}
static int tool_uptime(const char *args, char *out, size_t cap)
{
    (void)args;
    return snprintf(out, cap, "uptime_ms=%lu\r\n", (unsigned long)g_platform->uptime_ms());
}
static int tool_cycles(const char *args, char *out, size_t cap)
{
    (void)args;
    return snprintf(out, cap, "dwt_cycles=%lu clock_hz=%lu\r\n",
                    (unsigned long)g_platform->cpu_cycles(), (unsigned long)g_platform->clock_hz);
}
static int tool_heap(const char *args, char *out, size_t cap)
{
    (void)args;
    return snprintf(out, cap, "heap_free_bytes=%lu heap_min_ever_bytes=%lu\r\n",
                    (unsigned long)g_platform->heap_free_bytes(),
                    (unsigned long)g_platform->heap_min_ever_bytes());
}
static int tool_stack(const char *args, char *out, size_t cap)
{
    (void)args;
    if (g_platform->task_stack_free_bytes == NULL) {
        return snprintf(out, cap, "task_stack_free_bytes=unavailable in WiFi build\r\n");
    }
    return snprintf(out, cap, "task_stack_free_bytes_high_water=%lu\r\n",
                    (unsigned long)g_platform->task_stack_free_bytes());
}
static int tool_caps(const char *args, char *out, size_t cap)
{
    (void)args;
    return snprintf(out, cap,
                    "console=rtt_bidirectional; %s\r\n"
                    "tool_names=echo,uptime,cycles,heap,stack,capabilities\r\n",
                    g_platform->network_status ? g_platform->network_status :
                    "wifi=not_provisioned; llm=unconfigured; feishu=not_configured; gateway=not_configured");
}

static const mc_tool_t g_tools[] = {
    {"echo", "echo <text>  return text", tool_echo},
    {"uptime", "uptime       FreeRTOS uptime in ms", tool_uptime},
    {"cycles", "cycles       DWT CYCCNT sample", tool_cycles},
    {"heap", "heap         FreeRTOS heap free / minimum", tool_heap},
    {"stack", "stack        console task stack high-water mark", tool_stack},
    {"capabilities", "capabilities configured transport/provider boundaries", tool_caps},
};

int mc_tools_register(const mc_platform_t *platform)
{
    g_platform = platform;
    int count = 0;
    for (size_t i = 0; i < sizeof(g_tools) / sizeof(g_tools[0]); ++i) ++count;
    return count;
}

int mc_tools_list(char *out, size_t cap)
{
    int n = 0;
    for (size_t i = 0; i < sizeof(g_tools) / sizeof(g_tools[0]); ++i) {
        int w = snprintf(out + n, cap - (size_t)n, "  %-12s %s\r\n",
                         g_tools[i].name, g_tools[i].description);
        if (w < 0 || (size_t)w >= cap - (size_t)n) return -1;
        n += w;
    }
    return n;
}

int mc_tools_run(const char *line, char *out, size_t cap)
{
    const char *args = NULL;
    for (size_t i = 0; i < sizeof(g_tools) / sizeof(g_tools[0]); ++i) {
        size_t len = strlen(g_tools[i].name);
        if (strncmp(line, g_tools[i].name, len) == 0 &&
            (line[len] == '\0' || line[len] == ' ')) {
            args = line[len] == ' ' ? line + len + 1 : "";
            ++g_mc_tool_calls;
            int w = g_tools[i].run(args, out, cap);
            if (w < 0) return -1;
            if ((size_t)w >= cap) return -1;
            return w;
        }
    }
    return -1;
}
