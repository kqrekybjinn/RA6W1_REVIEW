#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    char ssid[33];
    char password[64];
} profile_t;

static bool valid_name(const char *ssid, size_t n)
{
    if (!n || n > 32) return false;
    /* rm_wifi_connect escapes these into a fixed 32-byte quoted SSID. */
    size_t escaped = n;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)ssid[i];
        if (c < 32 || c == 127 || c == '"' || c == '\\') return false;
        if (c == '/' || c == '\'') ++escaped;
    }
    return escaped <= 32;
}

static bool valid_profile(const profile_t *p)
{
    size_t k = strlen(p->password);
    if (!valid_name(p->ssid,strlen(p->ssid)) || k < 8 || k > 63) return false;
    for (size_t i = 0; i < k; ++i) {
        unsigned char c = (unsigned char)p->password[i];
        if (c < 32 || c > 126 || c == '"' || c == '\\') return false;
    }
    return true;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool decode(char *out, size_t cap, const char *s, const char *end)
{
    while (s < end) {
        char c = *s++;
        if (c == '+') c = ' ';
        else if (c == '%') {
            if (end - s < 2) return false;
            int a = hex_digit(*s++), b = hex_digit(*s++);
            if (a < 0 || b < 0) return false;
            c = (char)(a * 16 + b);
        }
        if (!c || cap <= 1) return false;
        *out++ = c;
        --cap;
    }
    *out = 0;
    return true;
}

/* One list item per SSID. Keep the first AP on equal RSSI.
 * Ignore open and enterprise entries for the personal password profile. */
static int best_ap(const WIFIScanResult_t *aps,const char *name,size_t n,unsigned *bands)
{
    int best=-1;
    *bands=0;
    for (int i=0;i<64;i++) {
        const WIFIScanResult_t *ap=&aps[i];
        if (ap->ucSSIDLength!=n || memcmp(ap->ucSSID,name,n)) continue;
        unsigned security=ap->xSecurity;
        if (security!=eWiFiSecurityWPA2 && security!=eWiFiSecurityWPA_WPA2_ext &&
            security!=eWiFiSecurityWPA2_WPA3_ext) continue;
        if (ap->ucChannel) *bands|=ap->ucChannel<=14 ? 1u : 2u;
        if (best<0 || (ap->cRSSI<0 && (aps[best].cRSSI>=0 || ap->cRSSI>aps[best].cRSSI)))
            best=i;
    }
    return best;
}

/* SSIDs are untrusted. Only put escaped text into the option body. */
static size_t add_network(char *out,size_t cap,const char *name,size_t n,int rssi,unsigned bands)
{
    if (!valid_name(name,n)) return 0;
    char safe[32*5+1];
    size_t used=0;
    for (size_t i=0;i<n;i++) {
        const char *entity=name[i]=='&'?"&amp;":name[i]=='<'?"&lt;":name[i]=='>'?"&gt;":NULL;
        if (entity) {
            memcpy(safe+used,entity,strlen(entity));
            used+=strlen(entity);
        } else safe[used++]=name[i];
    }
    safe[used]=0;
    const char *band[]={"","2.4 GHz · ","5 GHz · ","2.4/5 GHz · "};
    int len=snprintf(out,cap,"<option value=\"%s\">%s · %s%d dBm</option>",safe,safe,band[bands],rssi);
    if (len<0 || (size_t)len>=cap) {out[0]=0; return 0;}
    return (size_t)len;
}

static const char page[] =
    "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<style>body{max-width:24rem;margin:10vh auto;padding:1rem;font:17px system-ui;color:#173350}"
    "input,button,select{display:block;width:100%;box-sizing:border-box;padding:.8rem;font:inherit;"
    "border:1px solid #9aaebe;border-radius:8px;margin:.4rem 0 1rem}button{background:#195fde;color:white}</style>"
    "<h1>RA6W1 家庭网络</h1><p>请输入家中路由器的 WPA2 网络信息。网络名区分大小写。</p>"
    "<form method=post action=/join autocomplete=off>"
    "<label>附近的 WPA2 家庭网络<select onchange='this.form.elements.ssid.value=this.value'>"
    "<option value=''>选择网络或手动输入</option>";
static const char form_end[] =
    "</select></label>"
    "<label>Wi-Fi 名称<input name=ssid required maxlength=32 autocapitalize=off spellcheck=false></label>"
    "<label>Wi-Fi 密码<input name=password type=password required minlength=8 maxlength=63 autocomplete=new-password></label>"
    "<button>连接家庭网络</button></form><small>名称最多 32 字节，密码为 8–63 位可打印 ASCII 字符。两项均不支持双引号和反斜杠。</small>";

/* 0 = need another TCP segment. Only accept the local form, in its field order. */
static int parse_request(char *buf, size_t used, profile_t *p)
{
    if (memchr(buf, 0, used)) return 400;
    buf[used] = 0;
    char *end = strstr(buf, "\r\n\r\n");
    if (!end) return 0;
    if (!strncmp(buf, "GET / HTTP/1.", 13)) return 200;
    if (strncmp(buf, "POST /join HTTP/1.", 18)) return 404;
    end[2] = 0;
    char *length = strstr(buf, "\r\nContent-Length: ");
    bool valid = length && !strstr(length + 2, "\r\nContent-Length:") &&
        !strstr(buf, "\r\nTransfer-Encoding:") &&
        strstr(buf, "\r\nContent-Type: application/x-www-form-urlencoded") &&
        strstr(buf, "\r\nOrigin: http://10.0.0.1\r\n");
    end[2] = '\r';
    if (!valid) return 400;
    char *s = length + strlen("\r\nContent-Length: ");
    size_t n = 0;
    while (*s >= '0' && *s <= '9') {
        n = n * 10 + (size_t)(*s++ - '0');
        if (n > 320) return 400;
    }
    if (!n || *s != '\r') return 400;
    char *body = end + 4;
    if ((size_t)(buf + used - body) < n) return 0;
    if (body + n != buf + used || strncmp(body, "ssid=", 5)) return 400;
    char *sep = strchr(body, '&');
    if (!sep || strncmp(sep, "&password=", 10) || strchr(sep + 1, '&')) return 400;
    return decode(p->ssid, sizeof p->ssid, body + 5, sep) &&
           decode(p->password, sizeof p->password, sep + 10, body + n) &&
           valid_profile(p) ? 202 : 400;
}

