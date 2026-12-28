#include "app_task.h"
#include "rm_wifi.h"
#include "rm_wifi_helper.h"
#include "rm_map_persistant_w.h"
#include "iface_defs.h"
#include "net_common.h"
#include "lwip/netifapi.h"
#include "lwip/apps/dhcpserver.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "r_rtc_w_helper.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "example_root.h"
#include "deepseek_root.h"
#include "mc_core.h"
#if __has_include("telemetry_config.h")
#include "telemetry_config.h"
#endif
#if __has_include("mqtt_config.h")
#include "mqtt_config.h"
#endif
#include "deepseek.h"
#include "mbedtls/platform_util.h"
#include "SEGGER_RTT.h"
#include "portal.h"
#include "setup_key.h"
#include <stdio.h>
#ifdef MC_USE_INITIAL_WIFI
#include "../../secrets/wifi_config.h"
#endif

void microclaw_net_start(void);
void mc_check_button(void);
void mc_request_setup(void);
bool mc_request_reconnect(void);
bool mc_request_https(uint32_t utc, bool deepseek);
const char *mc_network_status(void);
bool mc_feishu_online(void);
bool mc_feishu_replying(void);
uint32_t mc_clock_utc(void);

static const char * volatile state = "wifi=starting";

static bool station_mode;
static bool ready;
static volatile bool reconnect_requested;
static volatile bool online;
#include "mc_energy.h"
static volatile uint32_t https_utc;
static bool ds_mode;
volatile bool mc_status_requested;
char mc_debug_key[65];
static TickType_t released;


const char *mc_network_status(void)
{
    return state;
}

static void report(const char *value)
{
    state = value;
    SEGGER_RTT_printf(0, "[NET] %s heap=%u min=%u\r\n", value,
        (unsigned)xPortGetFreeHeapSize(), (unsigned)xPortGetMinimumEverFreeHeapSize());
}

static void switch_mode(int mode)
{
    if (set_sys_mode(mode) || get_sys_mode() != mode) {
        report("wifi=mode_write_error");
        return;
    }
    report("wifi=restarting");
    vTaskDelay(pdMS_TO_TICKS(300));
    R_BSP_RetainedMemFlagClear();
    por_reset();
}

void mc_request_setup(void)
{
    if (ready && get_sys_mode() == WIFI_DEVICE_MODE_EXT_STATION)
        switch_mode(WIFI_DEVICE_MODE_EXT_AP_STATION);
}

bool mc_request_reconnect(void)
{
    if (!online) return false;
    reconnect_requested = true;
    return true;
}

/* BTN2 is separate from the SDK factory-reset and WPS inputs. */
void mc_check_button(void)
{

    if (!station_mode) return;
    bsp_io_level_t level;
    if (g_gpio_w.p_api->pinRead(g_gpio_w.p_ctrl, BSP_IO_PORT_00_PIN_11, &level) != FSP_SUCCESS) {
        station_mode = false;
        SEGGER_RTT_WriteString(0, "[NET] BTN2 read error\r\n");
        return;
    }
    if (level == BSP_IO_LEVEL_HIGH) released = xTaskGetTickCount();
    else if (xTaskGetTickCount() - released >= pdMS_TO_TICKS(3000)) {
        released = xTaskGetTickCount();
        mc_request_setup();
    }
}

/* One VEE record per profile. The first byte encodes the SSID byte count. */
static bool store_profile(const char *key, const profile_t *p)
{
    char value[98];
    snprintf(value, sizeof value, "%c%s%s", (int)strlen(p->ssid) + 64, p->ssid, p->password);
    return RM_MAP_PERSISTANT_W_Write_STRING(RM_MAP_PERSISTANT_W_get_ctrl(),
        ENV_GROUP_APPCFG, key, value) == FSP_SUCCESS;
}

static int load_profile(const char *key, profile_t *p)
{
    char *value;
    fsp_err_t rc = RM_MAP_PERSISTANT_W_Read_STRING(RM_MAP_PERSISTANT_W_get_ctrl(),
        ENV_GROUP_APPCFG, key, &value);
    if (rc == FSP_ERR_NOT_FOUND) return 0;
    if (rc != FSP_SUCCESS) return -1;
    size_t n = (size_t)(value[0] - 64);
    size_t len = strlen(value);
    if (!n || n > 32 || len < n + 9 || len > n + 64) return -1;
    memcpy(p->ssid, value + 1, n);
    p->ssid[n] = 0;
    memcpy(p->password, value + n + 1, len - n);
    return valid_profile(p) ? 1 : -1;
}

static void params(WIFINetworkParams_t *net, const char *ssid, const char *password)
{
    memset(net, 0, sizeof *net);
    net->ucSSIDLength = (uint8_t)strlen(ssid);
    memcpy(net->ucSSID, ssid, net->ucSSIDLength);
    net->xSecurity = eWiFiSecurityWPA2;
    net->xPassword.xWPA.ucLength = (uint8_t)strlen(password);
    memcpy(net->xPassword.xWPA.cPassphrase, password, net->xPassword.xWPA.ucLength);
}

static bool send_text(int fd, const char *s)
{
    size_t left = strlen(s);
    while (left) {
        int n = lwip_send(fd, s, left, 0);
        if (n <= 0) return false;
        s += n;
        left -= (size_t)n;
    }
    return true;
}

static bool serve(int fd, const char *options)
{
    char buf[2048];
    profile_t p;
    size_t used = 0;
    int code = 0;
    struct timeval timeout = {3, 0};
    if (lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) ||
        lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout)) {
        report("wifi=socket_timeout_error");
        return false;
    }
    TickType_t start = xTaskGetTickCount();
    while (!code && used < sizeof buf - 1 && xTaskGetTickCount() - start < pdMS_TO_TICKS(5000)) {
        int n = lwip_recv(fd, buf + used, sizeof buf - 1 - used, 0);
        if (n <= 0) return false;
        used += (size_t)n;
        code = parse_request(buf, used, &p);
    }
    if (code == 202 && !store_profile("MC_TRY", &p)) code = 500;
    const char *status = code == 200 ? "200 OK" : code == 202 ? "202 Accepted" :
        code == 500 ? "500 Storage Error" : "400 Bad Request";
    const char *body = code == 200 ? page : code == 202 ?
        "已收到。设备将重启试连，成功后保存。若配网热点再次出现，请重新连接并核对密码。" :
        code == 500 ? "写入失败，请重试。" : "请从 http://10.0.0.1/ 打开配网页，检查名称和密码后重试。";
    snprintf(buf, sizeof buf, "HTTP/1.1 %s\r\nContent-Type: text/html; charset=utf-8\r\n"
        "Cache-Control: no-store\r\nX-Frame-Options: DENY\r\nConnection: close\r\nContent-Length: %u\r\n\r\n",
        status, (unsigned)(strlen(body)+(code==200?strlen(options)+strlen(form_end):0)));
    if (!send_text(fd, buf) || !send_text(fd, body) ||
        (code==200 && (!send_text(fd,options) || !send_text(fd,form_end)))) SEGGER_RTT_WriteString(0, "[NET] response interrupted\r\n");
    return code == 202;
}

static char *scan_options(void)
{
    WIFIScanResult_t *aps=pvPortMalloc(64*sizeof *aps);
    char *html=pvPortMalloc(24576);
    unsigned count=0;
    size_t used=0;
    if (aps && html) {
        memset(aps,0,64*sizeof *aps);
        if (WIFI_Scan(aps,64)==eWiFiSuccess) {
            for (unsigned i=0;i<64;i++) {
                size_t n=aps[i].ucSSIDLength;
                if (!n || n>32) continue;
                unsigned bands;
                const char *name=(const char *)aps[i].ucSSID;
                if (best_ap(aps,name,n,&bands)!=(int)i) continue;
                size_t len=add_network(html+used,24576-used,name,n,aps[i].cRSSI,bands);
                used+=len;
                if (len) count++;
            }
        } else SEGGER_RTT_WriteString(0,"[NET] setup scan failed\r\n");
    } else SEGGER_RTT_WriteString(0,"[NET] setup scan allocation failed\r\n");
    vPortFree(aps);
    SEGGER_RTT_printf(0,"[NET] setup networks=%u\r\n",count);
    if (!used) {vPortFree(html); return NULL;}
    return html;
}

static void portal(const char *options)
{
    /* FSP 2.2.1 WIFI_ConfigureAP puts 8476 bytes on the 8 KiB worker stack. */
    WIFINetworkParamsExt_t *ap = pvPortMalloc(sizeof *ap);
    if (!ap) {
        report("wifi=ap_alloc_error");
        return;
    }
    memset(ap, 0, sizeof *ap);
    params(&ap->xNetworkParams, "RA6W1-Setup", MC_SETUP_KEY);
    ap->xNetworkParams.ucChannel = 6;
    ap->ucBand = eWiFiBand2G;
    ap->ucWiFi_mode = WIFI_MODE_BGN;
    ap->xApNetParams.ap_max_inactivity = 300;
    WIFIReturnCode_t configured = WIFI_ConfigureAPExt(ap);
    vPortFree(ap);
    if (configured != eWiFiSuccess) {
        report("wifi=ap_config_error");
        return;
    }
    if (WIFI_StartAP() != eWiFiSuccess) {
        report("wifi=ap_start_error");
        return;
    }
    struct netif *iface = rm_wifi_get_netif(WLAN1_IFACE);
    if (netif_get_index(iface) != WLAN1_IFACE + 2) {
        report("wifi=ap_interface_error");
        return;
    }
    ip4_addr_t ip, mask;
    IP4_ADDR(&ip, 10, 0, 0, 1);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    if (netifapi_netif_set_addr(iface, &ip, &mask, &ip) != ERR_OK ||
        netifapi_netif_set_up(iface) != ERR_OK) {
        report("wifi=ap_ip_error");
        return;
    }
    dhcps_cmd_param *dhcp = pvPortMalloc(sizeof *dhcp);
    if (!dhcp) {
        report("wifi=dhcp_alloc_error");
        return;
    }
    *dhcp = (dhcps_cmd_param){.cmd = DHCP_SERVER_STATE_START, .dhcps_interface = WLAN1_IFACE};
    dhcps_run(dhcp); /* SDK takes ownership. */
    int server = lwip_socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = lwip_htons(80), .sin_addr = {.s_addr = ip.addr}};
    struct timeval timeout = {1, 0};
    if (server < 0 || lwip_bind(server, (struct sockaddr *)&addr, sizeof addr) ||
        lwip_listen(server, 2) || lwip_setsockopt(server, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout)) {
        if (server >= 0) lwip_close(server);
        report("wifi=listen_error");
        return;
    }
    report("wifi=setup http://10.0.0.1/");
    TickType_t start = xTaskGetTickCount();
    while (xTaskGetTickCount() - start < pdMS_TO_TICKS(300000)) {
        int fd = lwip_accept(server, NULL, NULL);
        if (fd < 0) {
            if (errno == EAGAIN || errno == ETIMEDOUT) continue;
            report("wifi=accept_error");
            break;
        }
        bool joined = serve(fd,options);
        lwip_close(fd);
        if (joined) break;
    }
    lwip_close(server);
}

static bool using_initial;

/* Return the best visible profile from a single scan. Never persist the fallback. */
static bool select_network(WIFINetworkParams_t *net, const profile_t *saved,
                           const profile_t *initial, bool prefer_initial)
{
    WIFIScanResult_t *aps = pvPortMalloc(64 * sizeof *aps);
    if (!aps) {
        report("wifi=scan_alloc_error");
        return false;
    }
    const profile_t *order[] = {prefer_initial ? initial : saved, prefer_initial ? saved : initial};
    bool found = false;
    memset(aps,0,64*sizeof *aps);
    if (WIFI_Scan(aps, 64) == eWiFiSuccess) {
        for (unsigned k=0; k<2 && !found; ++k) {
            const profile_t *candidate = order[k];
            if (!candidate) continue;
            size_t len = strlen(candidate->ssid);
            unsigned bands;
            int i=best_ap(aps,candidate->ssid,len,&bands);
            if (i<0) continue;
            params(net,candidate->ssid,candidate->password);
            net->ucChannel=aps[i].ucChannel;
            using_initial=candidate==initial;
            SEGGER_RTT_printf(0,"[NET] profile=%s channel=%u rssi=%d bands=%u\r\n",
                using_initial ? "initial" : "saved",(unsigned)net->ucChannel,(int)aps[i].cRSSI,bands);
            found=true;
        }
        if (!found) report("wifi=waiting_for_network");
    } else report("wifi=scan_failed");
    vPortFree(aps);
    return found;
}

static bool ipv4_up(struct netif *iface)
{
    return netif_is_up(iface) && netif_is_link_up(iface) &&
           !ip4_addr_isany_val(*netif_ip4_addr(iface));
}

bool mc_request_https(uint32_t utc, bool deepseek)
{
    if (!online || https_utc) return false;
    if (deepseek && (!mc_debug_key[0] || mc_debug_key[64])) return false;
    ds_mode = deepseek;
    https_utc = utc;
    return true;
}

struct client {
        mbedtls_ssl_context ssl;
        mbedtls_ssl_config config;
        mbedtls_entropy_context entropy;
        mbedtls_ctr_drbg_context rng;
        mbedtls_x509_crt ca;
        mbedtls_net_context net;
        size_t capacity;
        char buf[];
};

static void tls_close(struct client *c)
{
    mbedtls_net_free(&c->net);
    mbedtls_ssl_free(&c->ssl);
    mbedtls_ssl_config_free(&c->config);
    mbedtls_x509_crt_free(&c->ca);
    mbedtls_ctr_drbg_free(&c->rng);
    mbedtls_entropy_free(&c->entropy);
    mbedtls_platform_zeroize(c, sizeof *c + c->capacity);
    vPortFree(c);
}

static struct client *tls_connect(const char *host, size_t capacity)
{
    bool cloud = strcmp(host,"example.com") != 0;
    struct client *c = pvPortMalloc(sizeof *c + capacity);
    if (!c) {
        SEGGER_RTT_WriteString(0,"[NET] TLS allocation failed\r\n");
        return NULL;
    }
    memset(c, 0, sizeof *c + capacity);
    c->capacity=capacity;
    mbedtls_net_init(&c->net);
    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->config);
    mbedtls_entropy_init(&c->entropy);
    mbedtls_ctr_drbg_init(&c->rng);
    mbedtls_x509_crt_init(&c->ca);
    const char *port="443";
    const unsigned char *ca=cloud ? deepseek_root : example_root;
    size_t ca_len=cloud ? sizeof deepseek_root : sizeof example_root;
#ifdef SB_HOST
    if (!strcmp(host,SB_HOST))
        { ca=sb_root; ca_len=sizeof sb_root; }
#endif
#ifdef BROKER_HOST
    if (!strcmp(host,BROKER_HOST)) {
        port=BROKER_PORT;
        ca=broker_root;
        ca_len=sizeof broker_root;
    }
#endif
    int rc=mbedtls_x509_crt_parse_der(&c->ca,ca,ca_len);
    if (rc) goto failed;
    rc = mbedtls_ctr_drbg_seed(&c->rng, mbedtls_entropy_func, &c->entropy, NULL, 0);
    if (rc) goto failed;
    rc = mbedtls_ssl_config_defaults(&c->config, MBEDTLS_SSL_IS_CLIENT,
                                     MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc) goto failed;
    if (cloud) mbedtls_ssl_conf_max_tls_version(&c->config, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_rng(&c->config, mbedtls_ctr_drbg_random, &c->rng);
    mbedtls_ssl_conf_ca_chain(&c->config, &c->ca, NULL);
    mbedtls_ssl_conf_authmode(&c->config, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_read_timeout(&c->config, cloud ? 30000 : 10000);
#ifdef SB_HOST
    if (!strcmp(host,SB_HOST)) mbedtls_ssl_conf_read_timeout(&c->config,6000);
#endif
#ifdef BROKER_HOST
    if (!strcmp(host,BROKER_HOST)) mbedtls_ssl_conf_read_timeout(&c->config,5000);
#endif
    rc = mbedtls_ssl_setup(&c->ssl, &c->config);
    if (rc) goto failed;
    rc = mbedtls_ssl_set_hostname(&c->ssl, host);
    if (rc) goto failed;
    rc = mbedtls_net_connect(&c->net, host, port, MBEDTLS_NET_PROTO_TCP);
    if (rc) goto failed;
    mbedtls_ssl_set_bio(&c->ssl, &c->net, mbedtls_net_send, mbedtls_net_recv, mbedtls_net_recv_timeout);
    rc = mbedtls_ssl_handshake(&c->ssl);
    if (rc) goto failed;
    return c;
failed:
    SEGGER_RTT_printf(0,"[NET] TLS failed rc=%d flags=%x\r\n",rc,
                      (unsigned)mbedtls_ssl_get_verify_result(&c->ssl));
    tls_close(c);
    return NULL;
}

static struct client *tls_open(const char *host)
{
    return tls_connect(host,8192);
}

static bool tls_write(struct client *c,const void *bytes,size_t length)
{
    const unsigned char *p=bytes;
    while(length) {
        int rc=mbedtls_ssl_write(&c->ssl,p,length);
        if(rc<=0) return false;
        p+=rc;
        length-=(size_t)rc;
    }
    return true;
}

static bool http_read(struct client *c, bool head)
{
    mbedtls_platform_zeroize(c->buf,c->capacity);
    size_t limit = head ? 12 : c->capacity-1;
    size_t used=0;
    while (used<limit) {
        int rc=mbedtls_ssl_read(&c->ssl,(unsigned char *)c->buf+used,limit-used);
        if (rc==MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) continue;
        if (rc==0 || rc==MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) break;
        if (rc<0) {
            SEGGER_RTT_printf(0,"[NET] HTTP read failed rc=%d\r\n",rc);
            return false;
        }
        used+=(size_t)rc;
        if (used>=7 && !memcmp(c->buf+used-7,"\r\n0\r\n\r\n",7)) break;
    }
    if (used<12 || (!head && used==limit)) return false;
    char prefix[13]={0};
    memcpy(prefix,c->buf,12);
    SEGGER_RTT_printf(0,"[NET] verified %s %s\r\n",mbedtls_ssl_get_version(&c->ssl),prefix);
    return true;
}

static bool http_exchange(struct client *c, const char *request, const char *body)
{
    if (!tls_write(c,request,strlen(request))) return false;
    /* History can exceed the response buffer. Send the serialized body separately. */
    if (body && !tls_write(c,body,strlen(body))) return false;
    return http_read(c,!body);
}

static bool http_post(struct client *c,const char *host,const char *path,const char *key,const char *body)
{
    int n=snprintf(c->buf,c->capacity,
        "POST %s HTTP/1.1\r\nHost: %s\r\n%s%s%sContent-Type: application/json\r\n"
        "Content-Length: %u\r\nConnection: close\r\n\r\n",
        path,host,key?"Authorization: Bearer ":"",key?key:"",key?"\r\n":"",
        (unsigned)strlen(body));
    return n>0 && (size_t)n<c->capacity && http_exchange(c,c->buf,body);
}

static bool ask_deepseek(const char *key)
{
    const char *host="api.deepseek.com";
    struct client *c=tls_open(host);
    if (!c) return false;
    bool ok=http_post(c,host,"/chat/completions",key,ds_body) && ds_response(c->buf);
    tls_close(c);
    SEGGER_RTT_WriteString(0,ok?"[DS] query_status accepted\r\n":"[DS] rejected\r\n");
    return ok;
}

static void https_probe(uint32_t utc)
{
    __time64_t stamp=utc,now;
    ra6w1_time64(&stamp,&now);
    if (ds_mode) {
        if (ask_deepseek(mc_debug_key)) mc_status_requested=true;
    } else {
        struct client *c=tls_open("example.com");
        if (!c) return;
        if (!http_exchange(c,"HEAD / HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n",NULL))
            SEGGER_RTT_WriteString(0,"[NET] https failed\r\n");
        tls_close(c);
    }
}

#include "mc_supply.h"
static void supply_push(const char *title,mc_supply_t settings);

static void telemetry_tick(bool feishu)
{
#ifdef SB_HOST
    static TickType_t last;
    static uint32_t reported;
    TickType_t now=xTaskGetTickCount();
    mc_supply_t s;
    supply_snapshot(&s);
    if (reported==s.rev && now-last<pdMS_TO_TICKS(mc_eco?15000:5000)) return;
    reported=s.rev;
    last=now;
    int8_t dbm;
    char signal[8]="null";
    if (WIFI_GetRSSI(&dbm)==eWiFiSuccess && dbm<0)
        snprintf(signal,sizeof signal,"%d",(int)dbm);
    char body[512];
    int size=snprintf(body,sizeof body,
        "{\"uptime_ms\":%lu,\"clock_hz\":160000000,\"heap_free_bytes\":%lu,"
        "\"heap_min_ever_bytes\":%lu,\"tool_calls\":%lu,\"errors\":%lu,"
        "\"rssi\":%s,\"feishu\":%s,\"dns_ok\":%s,"
        "\"supply\":{\"rev\":%u,\"ack\":%u,\"mv\":%u,\"ma\":%u,"
        "\"ovp_mv\":%u,\"ocp_ma\":%u,\"mode\":\"%s\",\"enabled\":%s,\"source\":\"%s\"}}",
        (unsigned long)((uint64_t)now*1000/configTICK_RATE_HZ),
        (unsigned long)xPortGetFreeHeapSize(),(unsigned long)xPortGetMinimumEverFreeHeapSize(),
        (unsigned long)g_mc_tool_calls,(unsigned long)g_mc_errors,signal,
        feishu?"true":"false",strstr(mc_network_status(),"dns=ok")?"true":"false",
        (unsigned)s.rev,(unsigned)s.ack,(unsigned)s.mv,(unsigned)s.ma,
        (unsigned)s.ovp_mv,(unsigned)s.ocp_ma,s.mode?"CC":"CV",
        s.enabled?"true":"false",supply_sources[s.source]);
    struct client *c=tls_connect(SB_HOST,3072);
    if (!c) { radio_failed=true; SEGGER_RTT_WriteString(0,"[SB] connection failed\r\n"); return; }
    int n=snprintf(c->buf,c->capacity,
        "POST /rest/v1/rpc/ra6w1_exchange HTTP/1.1\r\nHost: " SB_HOST "\r\n"
        "apikey: " SB_PUBLIC "\r\nX-Device-Key: " SB_DEVICE "\r\n"
        "Content-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n",size);
    char *json=n>0 && (size_t)n<c->capacity && http_exchange(c,c->buf,body)?http_payload(c->buf):NULL;
    cJSON *cmd=json?cJSON_ParseWithOpts(json,NULL,true):NULL;
    tls_close(c);
    mc_supply_t applied={0};
    bool ok=supply_receive(cmd,xTaskGetTickCount()-now,&applied);
    cJSON_Delete(cmd);
    if (applied.rev) supply_push("网页已更新电源设置",applied);
    if (!ok) radio_failed=true;
    SEGGER_RTT_printf(0,"[SB] %s wifi_stack_min_bytes=%u\r\n",ok?"accepted":"upload failed",
        (unsigned)(uxTaskGetStackHighWaterMark(NULL)*sizeof(StackType_t)));
#else
    (void)feishu;
#endif
}

static volatile bool feishu_up;
static volatile bool replying;
static volatile bool clock_synced;

bool mc_feishu_online(void) { return feishu_up; }
bool mc_feishu_replying(void) { return replying; }

uint32_t mc_clock_utc(void)
{
    if (!clock_synced) return 0;
    __time64_t now;
    ra6w1_time64(NULL,&now);
    return (uint32_t)now;
}

#ifdef BROKER_HOST
#include "mc_stream.h"
#endif
#include "feishu_board.h"

static void station(void)
{
    cJSON_Hooks hooks = {pvPortMalloc, vPortFree};
    cJSON_InitHooks(&hooks);
    if (load_bot()) mc_bot_ready=2;
#ifdef MC_VOICE
    voice_worker_start();
#endif
#ifdef BROKER_HOST
    if (xTaskCreate(stream_worker,"mqtt",4096,NULL,tskIDLE_PRIORITY+1,NULL)!=pdPASS)
        SEGGER_RTT_WriteString(0,"[MQ] task allocation failed\r\n");
#endif
    profile_t p;
    int trial = load_profile("MC_TRY", &p);
    int have = trial ? trial : load_profile("MC_HOME", &p);
    if (have < 0) {
        report("wifi=storage_error");
        return;
    }
    if (trial && RM_MAP_PERSISTANT_W_Erase(RM_MAP_PERSISTANT_W_get_ctrl(),
            ENV_GROUP_APPCFG, "MC_TRY") != FSP_SUCCESS) {
        report("wifi=trial_erase_error");
        return;
    }
    const profile_t *saved = have ? &p : NULL;
    const profile_t *initial = NULL;
#ifdef MC_USE_INITIAL_WIFI
    static const profile_t factory = {MC_WIFI_SSID, MC_WIFI_PASSWORD};
    if (!saved || strcmp(saved->ssid,factory.ssid)) initial = &factory;
#endif
    if (!saved && !initial) {
        report("wifi=press_BTN2_3s");
        return;
    }
    bool prefer_initial = false;
    WIFINetworkParams_t net;
    if (trial) params(&net,p.ssid,p.password);
    struct netif *iface = rm_wifi_get_netif(WLAN0_IFACE);
    unsigned retry_s = 5;
    for (;;) {
        while (!trial && !select_network(&net,saved,initial,prefer_initial)) {
            vTaskDelay(pdMS_TO_TICKS(retry_s * 1000U));
            if (retry_s < 20) retry_s *= 2;
        }
        report("wifi=associating");
        bool connected = WIFI_ConnectAP(&net) == eWiFiSuccess;
        report(connected ? "wifi=waiting_ipv4" : "wifi=association_timeout");
        /* The supplicant may complete after the SDK's five-second wait. */
        for (int i = 0; i < 40 && !ipv4_up(iface); ++i)
            vTaskDelay(pdMS_TO_TICKS(500));
        if (ipv4_up(iface)) {
            if (trial && !store_profile("MC_HOME", &p)) {
                report("wifi=ipv4_up_save_failed");
                return;
            }
            trial = 0;
            retry_s = 5;
            report("wifi=ipv4_up");
            char ip[16];
            ip4addr_ntoa_r(netif_ip4_addr(iface), ip, sizeof ip);
            SEGGER_RTT_printf(0, "[NET] address=%s\r\n", ip);
            struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
            struct addrinfo *answer;
            int rc = lwip_getaddrinfo("example.com", NULL, &hints, &answer);
            for (unsigned delay = 2; rc && delay <= 8 && ipv4_up(iface); delay *= 2) {
                report("wifi=ipv4_up dns=retrying");
                vTaskDelay(pdMS_TO_TICKS(delay * 1000U));
                if (!ipv4_up(iface)) break;
                rc = lwip_getaddrinfo("example.com", NULL, &hints, &answer);
            }
            if (rc == 0) lwip_freeaddrinfo(answer);
            report(rc == 0 ? "wifi=ipv4_up dns=ok" : "wifi=ipv4_up dns=failed");
            unsigned failures = 0;
            online = true;
            TickType_t retry=xTaskGetTickCount();
            bool clock_ready=false;
            while (ipv4_up(iface) && !reconnect_requested) {
                if (https_utc) {
                    https_probe(https_utc);
                    mbedtls_platform_zeroize(mc_debug_key, sizeof mc_debug_key);
                    https_utc = 0;
                }
                if (mc_bot_ready==3) {
                    clear_dialogue();
                    mc_bot_ready=save_bot()?2:0;
                    retry=xTaskGetTickCount();
                }
                if (!clock_ready && (int32_t)(xTaskGetTickCount()-retry)>=0) {
                    clock_ready=sync_clock("ntp.aliyun.com") || sync_clock("ntp.tencent.com");
#ifdef BROKER_HOST
                    stream_enabled=clock_ready;
#endif
                    if (!clock_ready) {
                        SEGGER_RTT_WriteString(0,"[NET] time sync failed\r\n");
                        retry=xTaskGetTickCount()+pdMS_TO_TICKS(15000);
                    }
                }
                if (clock_ready && mc_bot_ready && (int32_t)(xTaskGetTickCount()-retry)>=0) {
                    if (mc_bot_ready==2) mc_bot_ready=1;
                    if (mc_bot_ready==1 && bot_session(iface)) {
                        failures = 0;
                    } else if (saved && initial && ++failures >= 2) {
                        SEGGER_RTT_WriteString(0,"[NET] service unavailable, checking alternate\r\n");
                        break;
                    }
                    retry=xTaskGetTickCount()+pdMS_TO_TICKS(15000);
                }
                if (clock_ready && ipv4_up(iface) && !reconnect_requested) telemetry_tick(false);
                vTaskDelay(pdMS_TO_TICKS(250));
            }
#ifdef BROKER_HOST
            stream_enabled=false;
#endif
            radio_failed=true;
            online = false;
            twt_active=twt_pending=false;
            mbedtls_platform_zeroize(mc_debug_key, sizeof mc_debug_key);
            https_utc = 0;
            prefer_initial = !reconnect_requested && !using_initial;
            report(reconnect_requested ? "wifi=reconnecting" : "wifi=link_lost");
            reconnect_requested = false;
        } else {
            prefer_initial = !using_initial;
            report("wifi=ipv4_timeout");
            if (trial) {
                switch_mode(WIFI_DEVICE_MODE_EXT_AP_STATION);
                return;
            }
        }
        if (WIFI_Disconnect() != eWiFiSuccess) report("wifi=disconnect_failed");
        vTaskDelay(pdMS_TO_TICKS(retry_s * 1000U));
        if (retry_s < 20) retry_s *= 2;
    }
}

static void worker(void *arg)
{
    (void)arg;
    if (get_sys_mode() == WIFI_DEVICE_MODE_EXT_AP_STATION) {
        /* This SDK indexes the DHCP server by WLAN1 + 2, after loopback and WLAN0. */
        report("wifi=setup_starting");
        char *options=scan_options();
        portal(options ? options : "<option disabled>未发现可选网络，请手动输入</option>");
        vPortFree(options);
        switch_mode(WIFI_DEVICE_MODE_EXT_STATION);
    } else if (get_sys_mode() == WIFI_DEVICE_MODE_EXT_STATION) {
        station();
    } else {
        report("wifi=unexpected_mode");
    }
    vTaskDelete(NULL);
}

void microclaw_net_start(void)
{
    ready = true;
    if (get_sys_mode() == WIFI_DEVICE_MODE_EXT_STATION) {
        released = xTaskGetTickCount();
        station_mode = g_gpio_w.p_api->pinCfg(g_gpio_w.p_ctrl, BSP_IO_PORT_00_PIN_11,
            GPIO_W_CFG_PULLUP_ENABLE | GPIO_W_CFG_PORT_DIRECTION_INPUT) == FSP_SUCCESS;
        if (!station_mode) SEGGER_RTT_WriteString(0, "[NET] BTN2 unavailable\r\n");
    }
    if (xTaskCreate(worker, "wifi", 6144, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS)
        report("wifi=worker_create_error");
}
