/* RAM-only setpoints. No PWM, pin, driver or nonvolatile writes. */
#include "mc_assistant.h"
#include "mc_supply_words.h"

enum { SUPPLY_BOOT, SUPPLY_PAGE, SUPPLY_FEISHU };
static mc_supply_t supply={.mv=3000,.ma=500,.ovp_mv=24000,.ocp_ma=3000};
static const char *const supply_sources[]={"boot","page","feishu"};
#ifdef MC_VTEST
volatile uint32_t mc_supply_generation;
volatile bool mc_cv_pending;
static bool cv_busy;
static TickType_t cv_requested;
static const char *const cv_reasons[]={
    "输出关闭","未启动，电流采样未标定","未启动，电压采样未标定",
    "输出关闭，请检查保护状态、供电和 OUT 残压","未启动，请选恒压 1–5 V，电流 0.01–1 A",
    "未启动，网页仅保存预设","电压环运行中"
};
#endif

void supply_snapshot(mc_supply_t *s)
{
    taskENTER_CRITICAL();
    *s=supply;
#ifdef MC_VTEST
    if (mc_cv_latched) s->result=CV_FAULT;
    else if (mc_cv_active) { s->enabled=1; s->result=CV_ACTIVE; }
#endif
    taskEXIT_CRITICAL();
}

static bool supply_valid(const mc_supply_t *s)
{
    return s->mv<=24000 && s->ma<=3000 && s->ovp_mv>=100 && s->ovp_mv<=26000 &&
        s->ocp_ma>=10 && s->ocp_ma<=3500 && s->ovp_mv>=s->mv && s->ocp_ma>=s->ma &&
        !(s->mv%10 || s->ma%10 || s->ovp_mv%10 || s->ocp_ma%10);
}

#ifdef MC_VTEST
/* A request is consumed once, by the task that owns the shared mic/bridge pin. */
bool supply_take_cv(mc_supply_t *s,uint32_t *generation)
{
    taskENTER_CRITICAL();
    bool take=mc_cv_pending && xTaskGetTickCount()-cv_requested<pdMS_TO_TICKS(1000);
    if (take) {
        *s=supply;
        *generation=mc_supply_generation;
        cv_busy=true;
    } else if (mc_cv_pending) supply.result=CV_FAULT;
    mc_cv_pending=false;
    taskEXIT_CRITICAL();
    return take;
}

void supply_end_cv(uint32_t generation,bool started)
{
    taskENTER_CRITICAL();
    if (generation==mc_supply_generation)
        supply.result=started && !mc_cv_latched ? CV_OFF : CV_FAULT;
    cv_busy=false;
    taskEXIT_CRITICAL();
}
#endif

/* ASR and the page exchange can finish after another input has committed. */
static bool supply_commit(mc_supply_t *next,uint8_t source)
{
    uint32_t now=mc_clock_utc();
    taskENTER_CRITICAL();
    bool current=next->rev==supply.rev;
    if (current) {
#ifdef MC_VTEST
        bool start=source==SUPPLY_FEISHU && next->enabled;
        if (start && (mc_cv_pending || cv_busy || mc_cv_check(next)!=CV_LOCAL)) {
            taskEXIT_CRITICAL();
            return false;
        }
        mc_cv_pending=start;
        if (start) cv_requested=xTaskGetTickCount();
        next->result=next->enabled && !start ? (uint8_t)mc_cv_check(next) : CV_OFF;
        next->enabled=0;
        mc_supply_generation++;
#endif
        next->source=source;
        next->rev=now>supply.rev?now:supply.rev+1;
        supply=*next;
    }
    taskEXIT_CRITICAL();
    if (!current) return false;
    SEGGER_RTT_printf(0,"[SUPPLY] %s rev=%u ack=%u mv=%u ma=%u enabled=%u result=%u\r\n",
        supply_sources[source],(unsigned)next->rev,(unsigned)next->ack,
        (unsigned)next->mv,(unsigned)next->ma,(unsigned)next->enabled,(unsigned)next->result);
    return true;
}

static void supply_text(char *dst,size_t cap,const char *title,const mc_supply_t *s)
{
    snprintf(dst,cap,"%s\n%s · %s\n电压预设 %u.%02u V　电流预设（未闭环）%u.%02u A\n"
        "过压 %u.%02u V　过流预设（未启用）%u.%02u A",
        title,
#ifdef MC_VTEST
        cv_reasons[s->result],
#else
        s->enabled?"模拟输出已开启":"模拟输出已关闭",
#endif
        s->mode?"CC 预设":"CV 恒压",
        s->mv/1000u,s->mv/10u%100u,s->ma/1000u,s->ma/10u%100u,
        s->ovp_mv/1000u,s->ovp_mv/10u%100u,s->ocp_ma/1000u,s->ocp_ma/10u%100u);
}

/* Text and microphone commands share the Feishu source on both transports. */
static int supply_chat(const char *question,char *answer,size_t cap,mc_supply_t next,bool fresh)
{
#ifdef MC_VTEST
    /* Never inherit live gate state as an enable command. */
    next.enabled=0;
#else
    (void)fresh;
#endif
    int action=supply_parse(question,&next);
    if (!action) return 0;
    if (action<0 || !supply_valid(&next)) {
        snprintf(answer,cap,"电源设置未修改。请明确数值和单位，如“电压调到三伏，限流五百毫安”。"
            "支持 0–24 V、0–3 A，步进 0.01，保护阈值不能低于设定。");
        return -1;
    }
#ifdef MC_VTEST
    bool start=action==1 && next.enabled;
    if (start) {
        const char *p=question+strspn(question," \t");
        supply_word(&p,"请|麻烦");
        supply_word(&p,"帮我|帮忙");
        bool explicit_on=supply_word(&p,"开启|打开") && supply_word(&p,"电源输出|输出");
        supply_word(&p,"。|！|!|.");
        if (!fresh || !explicit_on || *p || next.mv!=3000 || next.mode) {
            snprintf(answer,cap,"%s",!fresh ? "启动请求过期，未执行。" :
                     "未启动。请先设为恒压 3 V，再单独说“开启输出”。");
            return -1;
        }
    }
#endif
    if (action==1 && !supply_commit(&next,SUPPLY_FEISHU)) {
        supply_snapshot(&next);
        supply_text(answer,cap,"设备忙、故障或其他入口已更新，本次未修改",&next);
        return -1;
    }
#ifdef MC_VTEST
    if (start) {
        snprintf(answer,cap,"已收到 3 V 启动请求。预检通过后运行最多 5 秒，以 OLED 的 CV ON 和 OUT 读数为准。");
        return 1;
    }
#endif
    if (action==2) supply_snapshot(&next);
    supply_text(answer,cap,action==2?"当前电源设置":"飞书已更新电源设置",&next);
    return action;
}

#ifdef SB_HOST
static bool supply_integer(cJSON *obj,const char *name,int max,int *value)
{
    cJSON *v=cJSON_GetObjectItemCaseSensitive(obj,name);
    if (!cJSON_IsNumber(v) || v->valuedouble<0 || v->valuedouble>max ||
        v->valuedouble>v->valueint) return false;
    *value=v->valueint;
    return true;
}

static bool supply_receive(cJSON *cmd,TickType_t elapsed,mc_supply_t *applied)
{
    if (!cJSON_IsObject(cmd)) return false;
    if (!cmd->child) return true;
    int rev,ack,mv,ma,ovp,ocp,ttl;
    mc_supply_t current;
    supply_snapshot(&current);
    cJSON *enabled=cJSON_GetObjectItemCaseSensitive(cmd,"enabled");
    const char *mode=cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cmd,"mode"));
    if (!supply_integer(cmd,"rev",INT32_MAX,&rev) || (uint32_t)rev!=current.rev ||
        !supply_integer(cmd,"ack",INT32_MAX,&ack) || (uint32_t)ack<=current.ack ||
        !supply_integer(cmd,"ttl_ms",30000,&ttl) || elapsed>=pdMS_TO_TICKS(ttl) ||
        !supply_integer(cmd,"mv",24000,&mv) || !supply_integer(cmd,"ma",3000,&ma) ||
        !supply_integer(cmd,"ovp_mv",26000,&ovp) || !supply_integer(cmd,"ocp_ma",3500,&ocp) ||
        !cJSON_IsBool(enabled) || !mode || (strcmp(mode,"CV") && strcmp(mode,"CC"))) return false;
    mc_supply_t next={.rev=(uint32_t)rev,.ack=(uint32_t)ack,.mv=(uint16_t)mv,.ma=(uint16_t)ma,
        .ovp_mv=(uint16_t)ovp,.ocp_ma=(uint16_t)ocp,.enabled=cJSON_IsTrue(enabled),.mode=!strcmp(mode,"CC")};
    if (!supply_valid(&next) || !supply_commit(&next,SUPPLY_PAGE)) return false;
    *applied=next;
    return true;
}
#endif
