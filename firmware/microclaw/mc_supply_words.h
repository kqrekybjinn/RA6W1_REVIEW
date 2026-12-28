/* Feishu text and transcribed speech. Commit only a complete command. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Ordered alternatives, longest spelling first. */
static bool supply_word(const char **text, const char *choices)
{
    while (*choices) {
        size_t n=strcspn(choices,"|");
        if (!strncmp(*text,choices,n)) {
            *text+=n;
            *text+=strspn(*text," \t");
            return true;
        }
        if (!choices[n]) break;
        choices+=n+1;
    }
    return false;
}

static int supply_digit(const char **text)
{
    static const char digits[]="零一二三四五六七八九";
    for (int i=0;i<10;i++) {
        if (!strncmp(*text,digits+3*i,3)) { *text+=3; return i; }
    }
    if (!strncmp(*text,"两",3)) { *text+=3; return 2; }
    return -1;
}

/* Chinese place values must be explicit. Reject ambiguous shorthand. */
static bool supply_spoken(const char **text,uint32_t *value)
{
    const char *p=*text;
    int d=supply_digit(&p);
    if (d<0 && !strncmp(p,"十",3)) d=1;
    if (d<0) return false;
    uint32_t prev=0,sum=0;
    bool zero=false;
    while (d>0) {
        unsigned place=supply_word(&p,"万")?10000u:supply_word(&p,"千")?1000u:
                       supply_word(&p,"百")?100u:supply_word(&p,"十")?10u:1u;
        if (prev && (place>=prev || zero!=(place*10<prev))) return false;
        sum+=(unsigned)d*place;
        if (place==1) break;
        prev=place;
        d=supply_digit(&p);
        zero=d==0;
        if (zero && (d=supply_digit(&p))<=0) return false;
    }
    if (sum>UINT16_MAX) return false;
    *value=sum;
    *text=p;
    return true;
}

/* Decimal arithmetic keeps millivolts and milliamps exact. Units are mandatory. */
static bool supply_amount(const char **text, bool *volts, uint16_t *result)
{
    const char *p=*text;
    uint32_t value=0,scale=1;
    if (*p>='0' && *p<='9') {
        do {
            value=value*10+(*p++-'0');
            if (value>UINT16_MAX) return false;
        } while (*p>='0' && *p<='9');
    } else if (!supply_spoken(&p,&value)) return false;
    if (*p=='.' || !strncmp(p,"点",3)) {
        p+=*p=='.'?1:3;
        for (;;) {
            int digit=*p>='0' && *p<='9'?*p++-'0':supply_digit(&p);
            if (digit<0) break;
            if (scale==1000) return false;
            scale*=10;
            value=value*10+(unsigned)digit;
        }
        if (scale==1) return false;
    }
    p+=strspn(p," \t");
    bool milli=supply_word(&p,"毫|m");
    if (supply_word(&p,"伏特|伏|V|v")) *volts=true;
    else if (supply_word(&p,"安培|安|A|a")) *volts=false;
    else return false;
    if (milli && scale!=1) return false;
    if (!milli) value*=1000/scale;
    if (value>UINT16_MAX) return false;
    *result=(uint16_t)value;
    *text=p;
    return true;
}

/* 0: ordinary read/chat, 1: staged edit, 2: read settings, -1: reject. */
static int supply_parse(const char *question, mc_supply_t *next)
{
    const char *p=question+strspn(question," \t");
    supply_word(&p,"请|麻烦");
    supply_word(&p,"帮我|帮忙");
    const char *body=p;
    supply_word(&p,"查询一下|查询|查看|看看|读一下");
    supply_word(&p,"当前的|现在的|当前|现在");
    if (supply_word(&p,"电源设置|电源设定|输出设置|电源状态|电源参数|输出状态|输出开关状态")) {
        supply_word(&p,"是多少|是什么|怎么样");
        supply_word(&p,"。|？|?|.");
        if (!*p) return 2;
    }
    p=body;
    mc_supply_t s=*next;
    const char *verbs="调节到|调整到|调整为|调整至|设置为|设置成|设置到|设定为|设置|设为|设成|调到|调为|调成|调至|改成|改为|切换到|切换为|切换成";
    enum { VOLT, AMP, OVP, OCP, MODE, SWITCH, AUTO_UNIT };
    unsigned seen=0;
    bool intent=false;
    for (;;) {
        unsigned field=AUTO_UNIT;
        supply_word(&p,"把|将");
        bool set=supply_word(&p,verbs);
        bool on=supply_word(&p,"打开|开启|启用");
        if (on || supply_word(&p,"关闭|关掉|停用")) {
            if (!supply_word(&p,"电源输出|模拟输出|输出")) goto invalid;
            field=SWITCH;
            s.enabled=on;
        } else {
            supply_word(&p,"模拟|电源的|电源");
            if (supply_word(&p,"过压保护|过压|OVP|ovp")) field=OVP;
            else if (supply_word(&p,"过流保护|过流|OCP|ocp")) field=OCP;
            else if (supply_word(&p,"输出电压|电压")) field=VOLT;
            else if (supply_word(&p,"输出电流|限流值|电流限制|限流|电流")) field=AMP;
            else if (supply_word(&p,"输出模式|模式")) field=MODE;
            else if (supply_word(&p,"输出开关|输出")) {
                if (supply_word(&p,"打开|开启|启用")) { field=SWITCH; s.enabled=1; }
                else if (supply_word(&p,"关闭|关掉|停用")) { field=SWITCH; s.enabled=0; }
            }
            if (field!=SWITCH) {
                if (set) supply_word(&p,"为");
                intent=set || supply_word(&p,verbs) || (field!=AUTO_UNIT && supply_word(&p,"为"));
                if (!intent && !seen && field==AUTO_UNIT) goto invalid;
                if (field==MODE || field==AUTO_UNIT) {
                    if (supply_word(&p,"恒压|CV|cv")) { field=MODE; s.mode=0; }
                    else if (supply_word(&p,"恒流|CC|cc")) { field=MODE; s.mode=1; }
                    else if (field==MODE) goto invalid;
                }
                if (field==MODE) supply_word(&p,"模式");
                else {
                    uint16_t value;
                    bool volts;
                    if (!supply_amount(&p,&volts,&value)) goto invalid;
                    if (field==AUTO_UNIT) field=volts ? VOLT : AMP;
                    if (volts!=(field==VOLT || field==OVP)) return -1;
                    if (field==VOLT) s.mv=value;
                    else if (field==AMP) s.ma=value;
                    else if (field==OVP) s.ovp_mv=value;
                    else s.ocp_ma=value;
                }
            }
        }
        if (seen & (1u<<field)) return -1;
        seen|=1u<<field;
        if (!*p || supply_word(&p,"。|！|!|.")) {
            if (*p) return -1;
            *next=s;
            return 1;
        }
        supply_word(&p,"，|,|、");
        supply_word(&p,"并且|并|然后|和");
    }
invalid:
    if (seen || (strstr(body,"输出") && (strstr(body,"开") || strstr(body,"关") ||
        strstr(body,"启用") || strstr(body,"停用")))) return -1;
    if (intent && (strstr(body,"电压") || strstr(body,"电流") || strstr(body,"输出") ||
        strstr(body,"限流") || strstr(body,"过压") || strstr(body,"过流") ||
        strpbrk(body,"0123456789"))) return -1;
    return 0;
}
