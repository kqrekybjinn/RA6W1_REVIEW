/* Wi-Fi task only. Credentials are provisioned separately from the firmware image. */
#include "feishu_event.h"
#include "mbedtls/base64.h"
#include "mbedtls/sha1.h"
#include <strings.h>

#define FS_HOST "open.feishu.cn"
struct credentials {
    char owner[48], secret[65], key[65];
};
static struct credentials bot;
char mc_bot[180]; /* staging only, after the debugger has written the complete record */
volatile uint32_t mc_bot_ready;
static uint32_t service_id;
static char recent[8][96];
static unsigned recent_index;

static bool load_bot(void)
{
    char *record;
    fsp_err_t rc=RM_MAP_PERSISTANT_W_Read_STRING(RM_MAP_PERSISTANT_W_get_ctrl(),
        ENV_GROUP_APPCFG,"MC_BOT",&record);
    if (rc==FSP_ERR_NOT_FOUND) return false;
    if (rc!=FSP_SUCCESS || sscanf(record,"%47[^:]:%64[^:]:%64s",bot.owner,bot.secret,bot.key)!=3) {
        SEGGER_RTT_WriteString(0,"[FS] credential read error\r\n");
        return false;
    }
    SEGGER_RTT_WriteString(0,"[FS] credentials loaded\r\n");
    return true;
}

static bool save_bot(void)
{
    fsp_err_t rc=RM_MAP_PERSISTANT_W_Write_STRING(RM_MAP_PERSISTANT_W_get_ctrl(),
        ENV_GROUP_APPCFG,"MC_BOT",mc_bot);
    mbedtls_platform_zeroize(mc_bot,sizeof mc_bot);
    if (rc!=FSP_SUCCESS) {
        SEGGER_RTT_printf(0,"[FS] save failed rc=%d\r\n",(int)rc);
        return false;
    }
    return load_bot();
}

/* Obtain UTC before opening any TLS connection on cold start. */
static bool sync_clock(const char *server)
{
    struct addrinfo hints={.ai_family=AF_INET,.ai_socktype=SOCK_DGRAM},*answer;
    if (lwip_getaddrinfo(server,"123",&hints,&answer)) return false;
    int fd=lwip_socket(AF_INET,SOCK_DGRAM,0);
    struct timeval timeout={3,0};
    uint8_t msg[48]={0x23};
    int n=-1;
    TickType_t sent=0,received=0;
    if (fd>=0 && !lwip_setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof timeout) &&
        !lwip_connect(fd,answer->ai_addr,answer->ai_addrlen)) {
        sent=xTaskGetTickCount();
        if (lwip_send(fd,msg,sizeof msg,0)==sizeof msg)
            n=lwip_recv(fd,msg,sizeof msg,0);
        received=xTaskGetTickCount();
    }
    if (fd>=0) lwip_close(fd);
    lwip_freeaddrinfo(answer);
    if (n!=48 || (msg[0]&7)!=4 || (msg[0]>>6)==3 || msg[1]==0 || msg[1]>15) return false;
    uint32_t seconds,fraction;
    memcpy(&seconds,msg+40,4);
    memcpy(&fraction,msg+44,4);
    uint32_t utc=lwip_ntohl(seconds)-2208988800U;
    /* The FSP clock setter accepts whole seconds. Estimate one-way delay
     * from the round trip and set it at the next second boundary. */
    const TickType_t hz=configTICK_RATE_HZ;
    TickType_t phase=(TickType_t)(((uint64_t)lwip_ntohl(fraction)*hz)>>32)+(received-sent)/2;
    if (utc<1704067200U || utc>2147483647U-1u-phase/hz) return false;
    utc+=1u+phase/hz;
    xTaskDelayUntil(&received,hz-phase%hz);
    __time64_t stamp=utc,now;
    ra6w1_time64(&stamp,&now);
    if (!supply.rev) supply.rev=utc;
    clock_synced=true;
    SEGGER_RTT_printf(0,"[FS] network UTC=%u\r\n",(unsigned)utc);
    return true;
}

static cJSON *feishu_post(const char *path,const char *token,const char *body)
{
    struct client *c=tls_open(FS_HOST);
    if (!c) return NULL;
    char *json=http_post(c,FS_HOST,path,token,body)?http_payload(c->buf):NULL;
    cJSON *root=json?cJSON_ParseWithOpts(json,NULL,true):NULL;
    tls_close(c);
    cJSON *code=ITEM(root,"code");
    if (!code) code=ITEM(root,"Code");
    if (!cJSON_IsNumber(code) || code->valueint!=0) {
        SEGGER_RTT_printf(0,"[FS] API error code=%d\r\n",code?code->valueint:-1);
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

#include "feishu_tools.h"

static bool feishu_text(const char *mid,const char *answer)
{
    char auth[192],token[512],path[160];
    snprintf(auth,sizeof auth,"{\"app_id\":\"" BOT_ID "\",\"app_secret\":\"%s\"}",bot.secret);
    cJSON *resp=feishu_post("/open-apis/auth/v3/tenant_access_token/internal",NULL,auth);
    mbedtls_platform_zeroize(auth,sizeof auth);
    const char *value=STR(resp,"tenant_access_token");
    bool ok=value && strlen(value)<sizeof token;
    if (ok) strcpy(token,value);
    cJSON_Delete(resp);
    if (!ok) return false;
    if (mid) snprintf(path,sizeof path,"/open-apis/im/v1/messages/%s/reply",mid);
    else strcpy(path,"/open-apis/im/v1/messages?receive_id_type=open_id");
    cJSON *inner=cJSON_CreateObject();
    cJSON_AddStringToObject(inner,"text",answer);
    char *content=cJSON_PrintUnformatted(inner);
    cJSON_Delete(inner);
    cJSON *outer=cJSON_CreateObject();
    if (!mid) cJSON_AddStringToObject(outer,"receive_id",bot.owner);
    cJSON_AddStringToObject(outer,"msg_type","text");
    cJSON_AddStringToObject(outer,"content",content);
    cJSON_free(content);
    char *body=cJSON_PrintUnformatted(outer);
    cJSON_Delete(outer);
    resp=body?feishu_post(path,token,body):NULL;
    cJSON_free(body);
    mbedtls_platform_zeroize(token,sizeof token);
    ok=resp!=NULL;
    cJSON_Delete(resp);
    return ok;
}

#ifdef MC_VOICE
#include "mc_asr.h"
#endif

static void supply_push(const char *title,mc_supply_t settings)
{
    char text[320];
    supply_text(text,sizeof text,title,&settings);
    bool ok=bot.owner[0] && feishu_text(NULL,text);
    SEGGER_RTT_WriteString(0,ok?"[FS] push ok\r\n":"[FS] push failed\r\n");
}

static bool reply_question(const char *mid,const char *question,bool fresh)
{
    char answer[REPLY_CAP];
    bool keep=false;
    mc_supply_t before;
    supply_snapshot(&before);
    if (!supply_chat(question,answer,sizeof answer,before,fresh))
        keep=answer_question(question,answer,sizeof answer);
    bool ok=feishu_text(mid,answer);
    if (ok && keep) remember_turn(question,answer);
    return ok;
}

static bool ws_read(struct client *c,uint8_t *out,size_t n)
{
    while(n) {
        int rc=mbedtls_ssl_read(&c->ssl,out,n);
        if (rc<=0) return false;
        n-=(size_t)rc;
        out+=rc;
    }
    return true;
}

static bool ws_upgrade(struct client *c,const char *host,const char *path)
{
    unsigned char random[16],key[64],digest[20],expect[32];
    size_t n;
    if (mbedtls_ctr_drbg_random(&c->rng,random,sizeof random) ||
        mbedtls_base64_encode(key,sizeof key,&n,random,sizeof random)) return false;
    int count=snprintf(c->buf,c->capacity,"GET %s HTTP/1.1\r\nHost: %s\r\n"
        "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n",path,host,key);
    if (count<0 || (size_t)count>=c->capacity || !tls_write(c,c->buf,(size_t)count)) return false;
    strcat((char *)key,"258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    if (mbedtls_sha1(key,strlen((char *)key),digest) ||
        mbedtls_base64_encode(expect,sizeof expect,&n,digest,sizeof digest)) return false;
    size_t used=0;
    do {
        if (used>=c->capacity-1 || !ws_read(c,(uint8_t *)c->buf+used,1)) return false;
        ++used;
    } while(used<4 || memcmp(c->buf+used-4,"\r\n\r\n",4));
    c->buf[used]=0;
    if (strncmp(c->buf,"HTTP/1.1 101 ",13)) return false;
    for (char *line=c->buf; (line=strstr(line,"\r\n"));) {
        line+=2;
        if (!strncasecmp(line,"Sec-WebSocket-Accept:",21)) {
            line+=21;
            line+=strspn(line," \t");
            return !strncmp(line,(char *)expect,n) && line[n]=='\r';
        }
    }
    return false;
}

static struct client *bot_connect(void)
{
    char body[192];
    snprintf(body,sizeof body,"{\"AppID\":\"" BOT_ID "\",\"AppSecret\":\"%s\"}",bot.secret);
    cJSON *root=feishu_post("/callback/ws/endpoint",NULL,body);
    mbedtls_platform_zeroize(body,sizeof body);
    char *url=STR(ITEM(root,"data"),"URL");
    if (!url) url=STR(ITEM(root,"Data"),"URL");
    struct client *c=NULL;
    if (url && !strncmp(url,"wss://",6)) {
        char *host=url+6,*path=strchr(host,'/'),*sid=strstr(host,"service_id=");
        if (path && sid && !strpbrk(url,"\r\n ")) {
            service_id=(uint32_t)strtoul(sid+11,NULL,10);
            char name[128];
            size_t len=(size_t)(path-host);
            if (len>4 && !memcmp(path-4,":443",4)) len-=4;
            if (len>10 && len<sizeof name && !memcmp(host+len-10,".feishu.cn",10)) {
                memcpy(name,host,len);
                name[len]=0;
                c=tls_open(name);
                if (c && !ws_upgrade(c,name,path)) {
                    SEGGER_RTT_WriteString(0,"[FS] upgrade failed\r\n");
                    tls_close(c);
                    c=NULL;
                }
            }
        }
    }
    cJSON_Delete(root);
    return c;
}

static bool ws_send(struct client *c,uint8_t opcode,uint8_t *buf,size_t n)
{
    uint8_t header[8]={ (uint8_t)(0x80|opcode),0 };
    size_t offset=2;
    if (n<126) header[1]=(uint8_t)(128+n);
    else {
        header[1]=254;
        header[2]=(uint8_t)(n>>8);
        header[3]=(uint8_t)n;
        offset=4;
    }
    uint8_t *mask=header+offset;
    if (mbedtls_ctr_drbg_random(&c->rng,mask,4)) return false;
    for(size_t i=0;i<n;++i) buf[i]^=mask[i%4];
    return tls_write(c,header,offset+4) && tls_write(c,buf,n);
}

static bool bot_receive(struct client *c,uint32_t connected)
{
    uint8_t h[2],*buf=(uint8_t *)c->buf;
    if (!ws_read(c,h,2) || (h[0]&240)!=128 || h[1]>=127) return false;
    size_t n=h[1];
    if (n==126) {
        uint8_t ext[2];
        if (!ws_read(c,ext,2)) return false;
        n=(size_t)ext[0]*256+ext[1];
    }
    if (n>c->capacity || !ws_read(c,buf,n)) return false;
    if (h[0]==137) return n<=125 && ws_send(c,10,buf,n);
    if (h[0]==136) return false;
    if (h[0]!=130) return true;
    char mid[96],question[QUESTION_CAP];
    uint32_t created;
    size_t ack=event_ack(buf,n,c->capacity,bot.owner,mid,question,&created);
    if (!ack) return true;
    if (!ws_send(c,2,buf,ack)) return false;
    if (!mid[0]) return true;
    for (unsigned i=0;i<8;i++) if (!strcmp(mid,recent[i])) return true;
    strcpy(recent[recent_index++%8],mid);
    SEGGER_RTT_WriteString(0,"[FS] owner query\r\n");
    replying=true;
    SEGGER_RTT_WriteString(0,reply_question(mid,question,created>=connected && mc_clock_utc()-created<=10u)?"[FS] reply ok\r\n":"[FS] reply failed\r\n");
    replying=false;
    return true;
}

/* J611 LED1 has a series resistor. The power pin layout frees ADC0. */
static void service_led(bsp_io_level_t level)
{
#ifdef MC_POWER_PINS
    const bsp_io_port_pin_t pin = BSP_IO_PORT_00_PIN_01; /* J201-4, JP10 removed */
#else
    const bsp_io_port_pin_t pin = BSP_IO_PORT_00_PIN_04;
#endif
    bsp_io_level_t actual;
    uint32_t cfg = GPIO_W_CFG_PORT_DIRECTION_OUTPUT | GPIO_W_CFG_DRV_8mA | GPIO_W_CFG_SLW_SLOW;
    cfg |= level == BSP_IO_LEVEL_HIGH ? GPIO_W_CFG_PORT_OUTPUT_HIGH : GPIO_W_CFG_PORT_OUTPUT_LOW;
    if (g_gpio_w.p_api->pinCfg(g_gpio_w.p_ctrl, pin, cfg) != FSP_SUCCESS ||
        g_gpio_w.p_api->pinRead(g_gpio_w.p_ctrl, pin, &actual) != FSP_SUCCESS ||
        actual != level) {
        SEGGER_RTT_printf(0, "[LED] P0_0%u output error\r\n", (unsigned)pin);
        return;
    }
    SEGGER_RTT_printf(0, "[LED] P0_0%u %s\r\n", (unsigned)pin,
                      actual == BSP_IO_LEVEL_HIGH ? "high" : "low");
}

static bool bot_session(struct netif *iface)
{
    SEGGER_RTT_WriteString(0,"[FS] connecting\r\n");
    struct client *ws=bot_connect();
    if (!ws) {
        radio_failed=true;
        SEGGER_RTT_WriteString(0,"[FS] connection failed\r\n");
        return false;
    }
    uint32_t connected=mc_clock_utc();
    feishu_up=true;
    service_led(BSP_IO_LEVEL_HIGH);
    SEGGER_RTT_WriteString(0,"[FS] connected\r\n");
    static bool announced;
    static TickType_t disconnected;
    if (!announced || xTaskGetTickCount()-disconnected>=pdMS_TO_TICKS(60000)) {
        mc_supply_t latest;
        supply_snapshot(&latest);
        supply_push(announced?"RA6W1 已恢复连接":"RA6W1 已上线",latest);
        announced=true;
    }
    TickType_t last_rx=xTaskGetTickCount(),last_ping=last_rx-pdMS_TO_TICKS(60*1000);
    while (ipv4_up(iface) && !reconnect_requested && !https_utc && mc_bot_ready==1) {
        TickType_t now=xTaskGetTickCount();
        if (now-last_rx>=pdMS_TO_TICKS(150*1000)) break;
        if (now-last_ping>=pdMS_TO_TICKS(60*1000)) {
            uint8_t ping[32];
            size_t n=ping_bytes(ping,service_id);
            if (!ws_send(ws,2,ping,n)) break;
            last_ping=now;
        }
        int poll_rc=mbedtls_ssl_check_pending(&ws->ssl)?1:mbedtls_net_poll(&ws->net,MBEDTLS_NET_POLL_READ,500);
        if (poll_rc<0) break;
        if (!poll_rc) {telemetry_tick(true); continue;}
        if (!bot_receive(ws,connected)) break;
        last_rx=xTaskGetTickCount();
    }
    if (!reconnect_requested && !https_utc) radio_failed=true;
    feishu_up=false;
    disconnected=xTaskGetTickCount();
    service_led(BSP_IO_LEVEL_LOW);
    tls_close(ws);
    SEGGER_RTT_WriteString(0,"[FS] disconnected\r\n");
    return true;
}

