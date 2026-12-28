#include "cJSON.h"
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>

static const char ds_body[] =
    "{\"model\":\"deepseek-flash\",\"thinking\":{\"type\":\"disabled\"},\"max_tokens\":96,"
    "\"messages\":[{\"role\":\"system\",\"content\":\"Use the tool to query board status.\"},"
    "{\"role\":\"user\",\"content\":\"查询状态\"}],"
    "\"tools\":[{\"type\":\"function\",\"function\":{\"name\":\"query_status\","
    "\"parameters\":{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}}}]}";

static bool status_call(const char *json)
{
    cJSON *root = cJSON_ParseWithOpts(json, NULL, true);
    cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    cJSON *choice = cJSON_GetArrayItem(choices, 0);
    cJSON *msg = cJSON_GetObjectItemCaseSensitive(choice, "message");
    cJSON *calls = cJSON_GetObjectItemCaseSensitive(msg, "tool_calls");
    cJSON *fn = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(calls, 0), "function");
    char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(fn, "name"));
    char *args = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(fn, "arguments"));
    cJSON *params = args ? cJSON_ParseWithOpts(args, NULL, true) : NULL;
    bool ok = cJSON_IsArray(choices) && cJSON_GetArraySize(choices) == 1 &&
              cJSON_IsArray(calls) && cJSON_GetArraySize(calls) == 1 &&
              name && !strcmp(name, "query_status") && cJSON_IsObject(params) && !params->child;
    cJSON_Delete(params);
    cJSON_Delete(root);
    return ok;
}

/* The non-streaming endpoint may still use HTTP chunk framing. */
static char *http_payload(char *http)
{
    char *body = strstr(http, "\r\n\r\n");
    if (!body || (strncmp(http,"HTTP/1.1 200 ",13) && strncmp(http,"HTTP/1.0 200 ",13))) return NULL;
    body += 4;
    if (*body == '{' || *body == ' ' || *body == '\n') return body;
    char *dst = body, *src = body;
    for (;;) {
        char *end;
        unsigned long size = strtoul(src, &end, 16);
        if (end == src || strncmp(end, "\r\n", 2)) return NULL;
        src = end + 2;
        if (!size) {
            if (strcmp(src, "\r\n")) return NULL;
            *dst = 0;
            return body;
        }
        if (size > strlen(src) || strncmp(src + size, "\r\n", 2)) return NULL;
        memmove(dst, src, size);
        dst += size;
        src += size + 2;
    }
}

static bool ds_response(char *http)
{
    char *payload = http_payload(http);
    return payload && status_call(payload);
}
