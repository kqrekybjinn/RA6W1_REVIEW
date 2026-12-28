/* Feishu Pbbp2 single-frame text events. Unknown or multipart messages never run tools. */
#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include "cJSON.h"

#define QUESTION_CAP 769
#define BOT_ID "YOUR_FEISHU_APP_ID"
#define ITEM(obj,key) cJSON_GetObjectItemCaseSensitive(obj,key)
#define STR(obj,key) cJSON_GetStringValue(ITEM(obj,key))

static bool field_is(cJSON *obj, const char *key, const char *expected)
{
    const char *v = STR(obj,key);
    return v && !strcmp(v, expected);
}

static bool owner_query(const char *data, size_t len, const char *owner, char mid[96], char question[QUESTION_CAP],uint32_t *created)
{
    cJSON *root = cJSON_ParseWithLength(data, len);
    cJSON *h = ITEM(root,"header"), *ev = ITEM(root,"event");
    cJSON *sender = ITEM(ev,"sender"), *msg = ITEM(ev,"message");
    const char *id = STR(msg,"message_id"), *content = STR(msg,"content");
    bool ok = false;
    *created=0;
    if (field_is(h,"app_id",BOT_ID) && field_is(h,"event_type","im.message.receive_v1") &&
        field_is(sender,"sender_type","user") && field_is(ITEM(sender,"sender_id"),"open_id",owner) &&
        field_is(msg,"chat_type","p2p") && field_is(msg,"message_type","text") &&
        content && id && !strncmp(id,"om_",3) && strlen(id)<96 &&
        !id[strspn(id,"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-")]) {
        cJSON *inner = cJSON_ParseWithOpts(content,NULL,true);
        const char *text = STR(inner,"text");
        if (text) {
            text += strspn(text," \t\r\n");
            ok = *text != 0;
            if (ok) {
                size_t length=strlen(text);
                while (length && strchr(" \t\r\n",text[length-1])) --length;
                if (length<QUESTION_CAP) {
                    memcpy(question,text,length);
                    question[length]=0;
                }
                else question[0]=0; /* Reply with the length limit without sending a partial query. */
            }
        }
        cJSON_Delete(inner);
        if (ok) {
            strcpy(mid,id);
            const char *ms=STR(msg,"create_time");
            if (ms && strlen(ms)==13 && strspn(ms,"0123456789")==13)
                *created=(uint32_t)(strtoull(ms,NULL,10)/1000u);
        }
    }
    cJSON_Delete(root);
    return ok;
}

static bool read_uint(const uint8_t **p,const uint8_t *end,uint64_t *out)
{
    *out = 0;
    for (unsigned shift=0; shift<64 && *p<end; shift+=7) {
        unsigned b = *(*p)++;
        if (shift==63 && b>1) return false;
        *out |= (uint64_t)(b&127) << shift;
        if (!(b&128)) return true;
    }
    return false;
}

/* Keep the original routing fields and replace only payload (field 8) for ACK. */
static size_t event_ack(uint8_t *buf,size_t len,size_t cap,const char *owner,char mid[96], char question[QUESTION_CAP],uint32_t *created)
{
    const uint8_t *p=buf,*end=buf+len,*payload=NULL;
    size_t n=0, start=0, tail=0;
    bool event=false, data=false;
    mid[0]=0;
    while (p<end) {
        size_t pos=(size_t)(p-buf);
        uint64_t key,v;
        if (!read_uint(&p,end,&key) || !read_uint(&p,end,&v)) return 0;
        if ((key&7)==0) {
            if (key==32) data=(v==1);
            continue;
        }
        if ((key&7)!=2 || v>(uint64_t)(end-p)) return 0;
        if (key==42 && v==13 && !memcmp(p,"\x0a\x04" "type\x12\x05" "event",13)) event=true;
        if (key==66) {
            start=pos;
            payload=p;
            n=(size_t)v;
            tail=(size_t)(p-buf)+n;
        }
        p+=(size_t)v;
    }
    static const char ack[]="\x42\x0c{\"code\":200}";
    if (!event || !data || !payload || start+sizeof ack-1+len-tail>cap) return 0;
    owner_query((const char *)payload,n,owner,mid,question,created);
    memmove(buf+start+sizeof ack-1,buf+tail,len-tail);
    memcpy(buf+start,ack,sizeof ack-1);
    return start+sizeof ack-1+len-tail;
}

static size_t ping_bytes(uint8_t *buf,uint32_t service)
{
    memcpy(buf,"\x08\x00\x10\x00\x18",5);
    size_t i=5;
    do {
        buf[i++]=(uint8_t)((service&127) | (service>=128 ? 128 : 0));
        service>>=7;
    } while (service);
    static const char control[]="\x20\x00\x2a\x0c\x0a\x04" "type\x12\x04" "ping";
    memcpy(buf+i,control,sizeof control-1);
    return i+sizeof control-1;
}
