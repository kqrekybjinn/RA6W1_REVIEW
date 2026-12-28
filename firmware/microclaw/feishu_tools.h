/* Owner-only dialogue. Only the board chooses which native functions a tool can reach. */
#include "mc_core.h"
#include "mc_assistant.h"

static mc_power_reader_t power_reader;
void mc_set_power_reader(mc_power_reader_t reader)
{
    power_reader=reader;
}

enum { UP=1, HEAP=2, NET=4, CPU=8, CLOCK=16, POWER=32 };
static const struct {const char *name,*description; unsigned mask;} tools[]={
    {"get_uptime","开机后持续运行了多久",UP},
    {"get_memory","当前空闲堆和本次启动以来最低空闲堆，单位字节",HEAP},
    {"get_network","当前 Wi-Fi 来源、RSSI、网络与飞书连接状态",NET},
    {"get_cpu","CPU 主频和周期计数，不含利用率",CPU},
    {"get_time","板端当前北京时间",CLOCK},
    {"query_status","整机状态概览、同时查询多项系统指标，不含电源",UP|HEAP|NET|CPU|CLOCK},
    {"get_power","本板电源的输入输出电压、电流、故障和MPPT状态，只读，单独调用",POWER},
    {"chat","普通聊天、问候、知识问答、解释原理或回顾聊天。直接填写回复，不用于当前设备数据或控制",0},
    {"unsupported","仅当问题涉及控制、凭证、缺少指代或不支持的测量时选此项，不执行动作",0}
};

static unsigned validate_call(cJSON *call)
{
    cJSON *fn=ITEM(call,"function");
    const char *args=STR(fn,"arguments"),*id=STR(call,"id");
    if (!field_is(call,"type","function") || !args || !id || !*id) return 0;
    cJSON *input=cJSON_ParseWithOpts(args,NULL,true);
    bool empty=cJSON_IsObject(input) && !input->child;
    cJSON_Delete(input);
    if (!empty) return 0;
    for (size_t i=0;i<sizeof tools/sizeof tools[0];i++)
        if (field_is(fn,"name",tools[i].name)) return tools[i].mask;
    return 0;
}

enum { HISTORY_TURNS=4, REPLY_CAP=1536 };
static struct {
    char question[QUESTION_CAP];
    char reply[REPLY_CAP];
} dialogue[HISTORY_TURNS];
static unsigned turn_count;

static void clear_dialogue(void)
{
    memset(dialogue,0,sizeof dialogue);
    turn_count=0;
}

/* Called only after the reply API accepted the answer. */
static void remember_turn(const char *question,const char *reply)
{
    if (turn_count==HISTORY_TURNS) {
        memmove(dialogue,dialogue+1,(HISTORY_TURNS-1)*sizeof dialogue[0]);
        --turn_count;
    }
    strcpy(dialogue[turn_count].question,question);
    strcpy(dialogue[turn_count].reply,reply);
    ++turn_count;
}

static void add_text(cJSON *messages,const char *role,const char *text)
{
    cJSON *msg=cJSON_CreateObject();
    cJSON_AddStringToObject(msg,"role",role);
    cJSON_AddStringToObject(msg,"content",text);
    cJSON_AddItemToArray(messages,msg);
}

static cJSON *new_question(const char *question,unsigned history)
{
    cJSON *req=cJSON_Parse("{\"model\":\"deepseek-flash\",\"thinking\":{\"type\":\"disabled\"},"
                          "\"max_tokens\":320,\"messages\":[],\"tools\":[]}");
    cJSON_AddStringToObject(req,"tool_choice","required");
    cJSON *messages=ITEM(req,"messages");
    add_text(messages,"system",
        "你是RA6W1板载助手。按最近对话理解指代和偏好。普通聊天、创作、知识问答、原理解释用chat，"
        "自然简洁地回答，不能声称读取设备或执行操作。查询本板当前数据必须调用相关只读工具，禁止猜测。"
        "电源实测单独用get_power。控制设备、读取凭证或不支持的测量选unsupported。"
        "旧读数仅作比较基准。问运行时间后追问比刚才多多少秒，要重新调用get_uptime，"
        "列两次uptime_ms和差值，换算秒。缺少基准请说明。收到工具结果后直接用中文解读，保留单位，限120字。");
    for (unsigned i=0;i<history;i++) {
        add_text(messages,"user",dialogue[i].question);
        add_text(messages,"assistant",dialogue[i].reply);
    }
    add_text(messages,"user",question);
    for (size_t i=0;i<sizeof tools/sizeof tools[0];i++) {
        cJSON *tool=cJSON_Parse("{\"type\":\"function\",\"function\":{\"parameters\":"
                                "{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}}}");
        cJSON *fn=ITEM(tool,"function");
        if (!strcmp(tools[i].name,"chat")) {
            cJSON *schema=cJSON_Parse("{\"type\":\"object\",\"properties\":{\"reply\":{\"type\":\"string\"}},"
                                      "\"required\":[\"reply\"],\"additionalProperties\":false}");
            cJSON_ReplaceItemInObjectCaseSensitive(fn,"parameters",schema);
        }
        cJSON_AddStringToObject(fn,"name",tools[i].name);
        cJSON_AddStringToObject(fn,"description",tools[i].description);
        cJSON_AddItemToArray(ITEM(req,"tools"),tool);
    }
    return req;
}

#ifndef MC_TEST_TOOLS
static cJSON *complete(cJSON *req)
{
    const char *host="api.deepseek.com";
    char *body=cJSON_PrintUnformatted(req);
    if (!body) return NULL;
    struct client *c=tls_open(host);
    char *json=c && http_post(c,host,"/chat/completions",bot.key,body)?http_payload(c->buf):NULL;
    cJSON_free(body);
    cJSON *root=json?cJSON_ParseWithOpts(json,NULL,true):NULL;
    if (c) tls_close(c);
    cJSON *choice=cJSON_GetArrayItem(ITEM(root,"choices"),0);
    cJSON *msg=NULL;
    if (field_is(choice,"finish_reason","tool_calls") || field_is(choice,"finish_reason","stop"))
        msg=cJSON_DetachItemFromObjectCaseSensitive(choice,"message");
    cJSON_Delete(root);
    return msg;
}

static void sample_tools(unsigned mask,char out[512])
{
    char part[128];
    out[0]=0;
    if (mask&UP) {
        int n=mc_tools_run("uptime",part,sizeof part);
        strcat(out,n>0?part:"运行时间不可用\n");
    }
    if (mask&HEAP) {
        int n=mc_tools_run("heap",part,sizeof part);
        strcat(out,n>0?part:"堆数据不可用\n");
    }
    if (mask&NET) {
        int8_t rssi;
        char signal[32]="不可用";
        if (WIFI_GetRSSI(&rssi)==eWiFiSuccess && rssi<0)
            snprintf(signal,sizeof signal,"%d dBm",(int)rssi);
        snprintf(part,sizeof part,"%s %s RSSI=%s 飞书%s\n",
            using_initial?"初始热点":"配网网络",mc_network_status(),signal,
            mc_feishu_online()?"已连接":"未连接");
        strcat(out,part);
    }
    if (mask&CPU) {
        int n=mc_tools_run("cycles",part,sizeof part);
        strcat(out,n>0?part:"CPU 数据不可用\n");
    }
    if (mask&CLOCK) {
        __time64_t now;
        ra6w1_time64(NULL,&now);
        snprintf(part,sizeof part,"北京时间 %02u:%02u:%02u\n",
            (unsigned)((now/3600+8)%24),(unsigned)((now/60)%60),(unsigned)(now%60));
        strcat(out,part);
    }
}

#else
static cJSON *complete(cJSON *req);
static void sample_tools(unsigned mask,char out[512]);
#define SEGGER_RTT_printf(...) ((void)0)
#define SEGGER_RTT_WriteString(...) ((void)0)
#endif

static bool respond(const char *question,char *out,size_t cap,unsigned history)
{
    if (!*question) {
        snprintf(out,cap,"问题超过 768 字节，请缩短后重试。");
        return false;
    }
    SEGGER_RTT_printf(0,"[DS] history=%u\r\n",history);
    cJSON *req=new_question(question,history);
    cJSON *msg=complete(req);
    cJSON *messages=ITEM(req,"messages"),*calls=ITEM(msg,"tool_calls");
    int count=cJSON_GetArraySize(calls);
    if (!msg) {
        SEGGER_RTT_WriteString(0,"[DS] selection failed\r\n");
        snprintf(out,cap,"DeepSeek 请求失败，未执行板端查询。");
        cJSON_Delete(req);
        return false;
    }
    cJSON_AddItemToArray(messages,msg);
    unsigned masks[5],seen=0;
    if (!cJSON_IsArray(calls) || count<1 || count>5) goto rejected;
    cJSON *first=cJSON_GetArrayItem(calls,0);
    cJSON *fn=ITEM(first,"function");
    if (count==1 && field_is(first,"type","function") && field_is(fn,"name","chat")) {
        const char *args=STR(fn,"arguments");
        cJSON *input=args?cJSON_ParseWithOpts(args,NULL,true):NULL;
        const char *text=STR(input,"reply");
        bool valid=cJSON_IsObject(input) && text && *text && strlen(text)<cap && !input->child->next;
        if (valid) strcpy(out,text);
        cJSON_Delete(input);
        if (!valid) goto rejected;
        SEGGER_RTT_WriteString(0,"[DS] chat ok\r\n");
        cJSON_Delete(req);
        return true;
    }
    for (int i=0;i<count;i++) {
        masks[i]=validate_call(cJSON_GetArrayItem(calls,i));
        if (!masks[i] || (seen&masks[i])) goto rejected;
        if (masks[i]==POWER && count!=1) goto rejected;
        seen|=masks[i];
    }
    char facts[512];
    size_t used=0;
    for (int i=0;i<count;i++) {
        cJSON *call=cJSON_GetArrayItem(calls,i);
        SEGGER_RTT_printf(0,"[DS] tool=%s\r\n",STR(ITEM(call,"function"),"name"));
        char result[512];
        if (masks[i]==POWER) {
            mc_power_snapshot_t st;
            if (!power_reader || !power_reader(&st)) {
                snprintf(out,cap,"电源采样未接入或数据无效，暂无实时电源读数。");
                cJSON_Delete(req);
                return false;
            }
            snprintf(result,sizeof result,"Vin=%ld mV Iin=%ld mA Vout=%ld mV Iout=%ld mA fault=%d MPPT=%d\n",
                     (long)st.vin_mv,(long)st.iin_ma,(long)st.vout_mv,(long)st.iout_ma,st.fault,st.mppt);
        } else sample_tools(masks[i],result);
        cJSON *reply=cJSON_CreateObject();
        cJSON_AddStringToObject(reply,"role","tool");
        cJSON_AddStringToObject(reply,"tool_call_id",STR(call,"id"));
        cJSON_AddStringToObject(reply,"content",result);
        cJSON_AddItemToArray(messages,reply);
        size_t n=strlen(result);
        if (used+n>=sizeof facts) goto rejected;
        memcpy(facts+used,result,n+1);
        used+=n;
    }
    cJSON_DeleteItemFromObjectCaseSensitive(req,"tool_choice");
    cJSON_AddStringToObject(req,"tool_choice","none");
    cJSON *final=complete(req);
    const char *answer=STR(final,"content");
    if (answer && *answer && strlen(answer)+used+32<cap && !ITEM(final,"tool_calls")) {
        snprintf(out,cap,"%s\n\n板端实测\n%s",answer,facts);
        SEGGER_RTT_WriteString(0,"[DS] answer ok\r\n");
    } else {
        snprintf(out,cap,"DeepSeek 未生成完整解读，板端实测如下\n%s",facts);
        SEGGER_RTT_WriteString(0,"[DS] answer failed, returning samples\r\n");
    }
    cJSON_Delete(final);
    cJSON_Delete(req);
    return true;
rejected:
    SEGGER_RTT_WriteString(0,"[DS] no valid read-only call\r\n");
    snprintf(out,cap,"这次请求无法处理。可说“查询电源设置”或“电压调到三伏，限流五百毫安”。电流仅保存预设，未实现恒流控制。");
    cJSON_Delete(req);
    return false;
}

static bool answer_question(const char *question,char *out,size_t cap)
{
    if (!strcmp(question,"清空对话") || !strcmp(question,"新对话")) {
        clear_dialogue();
        SEGGER_RTT_WriteString(0,"[DS] history cleared\r\n");
        snprintf(out,cap,"已清空板端对话记忆。");
        return false;
    }
    return respond(question,out,cap,turn_count);
}

bool mc_voice_turn(const char *transcript,mc_speech_sink_t speak)
{
    if (!transcript || !*transcript || strlen(transcript)>=QUESTION_CAP || !speak) return false;
    char answer[REPLY_CAP];
    respond(transcript,answer,sizeof answer,0);
    char *footer=strstr(answer,"\n\n板端实测\n");
    if (footer) *footer=0;
    return speak(answer);
}
