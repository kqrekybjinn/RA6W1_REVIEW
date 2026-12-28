#include "mc_core.h"
#include <stdio.h>
#include <string.h>

volatile uint32_t g_mc_commands;
volatile uint32_t g_mc_errors;
volatile uint32_t g_mc_tool_calls;

static const mc_platform_t *g_platform;
static char g_last_user[96];
static char g_last_reply[160];
static uint32_t g_turn;

static int status_line(char *out, size_t cap)
{
    char stack[16] = "unavailable";
    if (g_platform->task_stack_free_bytes) {
        snprintf(stack, sizeof stack, "%lu", (unsigned long)g_platform->task_stack_free_bytes());
    }
    return snprintf(out, cap,
        "MICROCLAW %s platform=%s clock_hz=%lu uptime_ms=%lu cpu_cycles=%lu\r\n"
        "heap_free_bytes=%lu heap_min_ever_bytes=%lu task_stack_free_bytes=%s\r\n"
        "commands=%lu tool_calls=%lu errors=%lu turns=%lu\r\n",
        MICROCLAW_VERSION, g_platform->platform_name, (unsigned long)g_platform->clock_hz,
        (unsigned long)g_platform->uptime_ms(), (unsigned long)g_platform->cpu_cycles(),
        (unsigned long)g_platform->heap_free_bytes(), (unsigned long)g_platform->heap_min_ever_bytes(),
        stack, (unsigned long)g_mc_commands,
        (unsigned long)g_mc_tool_calls, (unsigned long)g_mc_errors, (unsigned long)g_turn);
}

static int help_line(char *out, size_t cap)
{
    return snprintf(out, cap,
        "MicroClaw RA6W1 commands:\r\n"
        " help | status | tools | history | clear | selftest\r\n"
        " wifi | wifi reconnect | wifi setup | https <UTC Unix seconds>\r\n"
        " ds_status <UTC Unix seconds>  DeepSeek read-only query (debug key required)\r\n"
        " tool <name> [args]   call an on-device tool\r\n"
        " agent <text>         offline local policy; local commands only\r\n"
        "Use SEGGER RTT channel 0 (bidirectional); end lines with LF or CR.\r\n");
}

void mc_core_init(const mc_platform_t *platform)
{
    g_platform = platform;
    g_mc_commands = 0; g_mc_errors = 0; g_mc_tool_calls = 0; g_turn = 0;
    g_last_user[0] = '\0'; g_last_reply[0] = '\0';
    (void)mc_tools_register(platform);
}

static int handle_agent(const char *text, char *out, size_t cap)
{
    int n = 0;
    const char *msg = text && *text ? text : "";
    snprintf(g_last_user, sizeof(g_last_user), "%s", msg);
    if (strstr(msg, "你好") || strstr(msg, "hello") || strstr(msg, "Hello") || strstr(msg, "hi")) {
        n = snprintf(out, cap, "MicroClaw: 你好，我是运行在 EK-RA6W1 上的板端离线代理。当前没有连接大模型。\r\n");
    } else if (strstr(msg, "status") || strstr(msg, "状态")) {
        n = snprintf(out, cap, "MicroClaw: local status intent -> ");
        int more = status_line(out + n, cap - (size_t)n);
        if (more < 0) return -1;
        n += more;
    } else if (strstr(msg, "help") || strstr(msg, "帮助")) {
        n = help_line(out, cap);
    } else if (strstr(msg, "tools") || strstr(msg, "capabilities")) {
        n = snprintf(out, cap, "MicroClaw: On-device tools:\r\n");
        int more = mc_tools_list(out + n, cap - (size_t)n);
        if (more < 0) return -1;
        n += more;
    } else if (strncmp(msg, "echo ", 5) == 0) {
        n = snprintf(out, cap, "MicroClaw echo: %s\r\n", msg + 5);
    } else if (strncmp(msg, "tool ", 5) == 0) {
        n = snprintf(out, cap, "MicroClaw tool -> ");
        int more = mc_tools_run(msg + 5, out + n, cap - (size_t)n);
        if (more < 0) return -1;
        n += more;
    } else {
        n = snprintf(out, cap,
            "MicroClaw: 离线策略未识别该输入；当前没有配置模型网关，不能生成自由文本回答。\r\n"
            "可试 agent hello / agent status / agent tools / agent echo <text> / agent tool uptime。\r\n");
    }
    if (n < 0 || (size_t)n >= cap) return -1;
    snprintf(g_last_reply, sizeof(g_last_reply), "%s", out);
    ++g_turn;
    return n;
}

int mc_core_handle(const char *line, char *out, size_t cap)
{
    if (!line || !out || cap == 0) return -1;
    char local[256];
    snprintf(local, sizeof(local), "%s", line);
    size_t len = strlen(local);
    while (len > 0 && (local[len - 1] == '\r' || local[len - 1] == '\n' ||
                       local[len - 1] == ' ' || local[len - 1] == '\t')) local[--len] = '\0';
    const char *p = local;
    while (*p == ' ' || *p == '\t') ++p;
    if (!*p) return 0;
    ++g_mc_commands;
    int n;
    if (strcmp(p, "help") == 0) n = help_line(out, cap);
    else if (strcmp(p, "status") == 0) n = status_line(out, cap);
    else if (strcmp(p, "tools") == 0) {
        n = snprintf(out, cap, "On-device tools:\r\n");
        if (n < 0 || (size_t)n >= cap) return -1;
        int more = mc_tools_list(out + n, cap - (size_t)n);
        if (more < 0) return -1;
        n += more;
    }
    else if (strcmp(p, "clear") == 0) {
        g_turn = 0; g_last_user[0] = '\0'; g_last_reply[0] = '\0';
        n = snprintf(out, cap, "MicroClaw: local session cleared\r\n");
    } else if (strcmp(p, "history") == 0) {
        if (g_turn == 0) n = snprintf(out, cap, "(no local turns)\r\n");
        else n = snprintf(out, cap, "turns=%lu last_user=\"%s\"\r\nlast_reply=\"%s\"\r\n",
                          (unsigned long)g_turn, g_last_user, g_last_reply);
    } else if (strcmp(p, "selftest") == 0) n = mc_core_selftest(out, cap);
    else if (strncmp(p, "agent", 5) == 0 && (p[5] == '\0' || p[5] == ' ')) {
        const char *arg = p[5] ? p + 6 : "";
        n = handle_agent(arg, out, cap);
    } else if (strncmp(p, "tool ", 5) == 0) n = mc_tools_run(p + 5, out, cap);
    else {
        ++g_mc_errors;
        n = snprintf(out, cap, "unknown command. Type help.\r\n");
    }
    if (n < 0 || (size_t)n >= cap) { ++g_mc_errors; return -1; }
    return n;
}

static int run_checks(char *out, size_t cap)
{
    static const char *commands[] = {
        "help", "status", "tools", "agent hello", "agent status", "agent tools",
        "agent echo microclaw", "agent tool uptime", "history", "clear", "history",
        "tool capabilities", "unknown-command"
    };
    const char *expected[] = {
        "MicroClaw RA6W1 commands", "platform=", "uptime", "你好", "platform=",
        "On-device tools", "MicroClaw echo: microclaw", "uptime_ms=", "last_user=",
        "session cleared", "(no local turns)",
        g_platform->network_status ? g_platform->network_status : "llm=unconfigured", "unknown command"
    };
    char scratch[1280];
    int used = 0, passed = 0, failed = 0;
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        int n = mc_core_handle(commands[i], scratch, sizeof(scratch));
        int ok = n > 0 && strstr(scratch, expected[i]) != NULL;
        if (ok) ++passed; else ++failed;
        int w = snprintf(out + used, cap - (size_t)used, "[%s] %s\r\n",
                         ok ? "PASS" : "FAIL", commands[i]);
        if (w < 0 || (size_t)w >= cap - (size_t)used) return -1;
        used += w;
    }
    int w = snprintf(out + used, cap - (size_t)used,
                     "SELFTEST_RESULT passed=%d failed=%d total=%d\r\n", passed, failed, passed + failed);
    if (w < 0 || (size_t)w >= cap - (size_t)used) return -1;
    return used + w;
}

int mc_core_selftest(char *out, size_t cap)
{
    /* The checks deliberately issue clear and an invalid command. */
    char user[sizeof g_last_user], reply[sizeof g_last_reply];
    memcpy(user, g_last_user, sizeof user);
    memcpy(reply, g_last_reply, sizeof reply);
    uint32_t turn = g_turn, commands = g_mc_commands;
    uint32_t errors = g_mc_errors, calls = g_mc_tool_calls;
    int result = run_checks(out, cap);
    memcpy(g_last_user, user, sizeof user);
    memcpy(g_last_reply, reply, sizeof reply);
    g_turn = turn;
    g_mc_commands = commands;
    g_mc_errors = errors;
    g_mc_tool_calls = calls;
    return result;
}

