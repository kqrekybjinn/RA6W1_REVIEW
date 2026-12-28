/* MQTT 3.1.1: clean session, QoS 0, no retain, no subscriptions.
 * All strings have fixed build-time lengths. Only one-byte remaining lengths. */
static volatile bool stream_enabled;

static size_t mq_field(unsigned char *out,const char *value)
{
    size_t n=strlen(value);
    out[0]=0;
    out[1]=(unsigned char)n;
    memcpy(out+2,value,n);
    return n+2;
}

static bool mq_ack(struct client *c,const unsigned char *expected,size_t size)
{
    unsigned char data[4];
    size_t done=0;
    while (done<size) {
        int n=mbedtls_ssl_read(&c->ssl,data+done,size-done);
        if (n<=0) return false;
        done+=(size_t)n;
    }
    if (size==4 && data[3]) SEGGER_RTT_printf(0,"[MQ] connack=%u\r\n",(unsigned)data[3]);
    return !memcmp(data,expected,size);
}

static void stream_session(struct client *c)
{
    unsigned char packet[128]={0x10,0,0,4,'M','Q','T','T',4,0xc2,0,45};
    _Static_assert(12+3+sizeof BROKER_CLIENT+sizeof BROKER_USER+sizeof BROKER_PASSWORD<=128,"MQTT credentials too long");
    size_t n=12;
    n+=mq_field(packet+n,BROKER_CLIENT);
    n+=mq_field(packet+n,BROKER_USER);
    n+=mq_field(packet+n,BROKER_PASSWORD);
    packet[1]=(unsigned char)(n-2);
    bool sent=tls_write(c,packet,n);
    mbedtls_platform_zeroize(packet,sizeof packet);
    if (!sent || !mq_ack(c,(const unsigned char[]){0x20,2,0,0},4)) return;
    SEGGER_RTT_WriteString(0,"[MQ] connected\r\n");
    _Static_assert(sizeof BROKER_TOPIC+3+24<=128,"MQTT topic too long");
    packet[0]=0x30;
    n=2+mq_field(packet+2,BROKER_TOPIC);
    packet[1]=(unsigned char)(n-2+24);
    unsigned char *data=packet+n;
    unsigned seq=0;
    uint32_t last_rev=0;
    bool was_enabled=false;
    TickType_t ping=xTaskGetTickCount();
    int8_t signal=0;
    while (stream_enabled) {
        if (!(seq%10) && (WIFI_GetRSSI(&signal)!=eWiFiSuccess || signal>=0)) signal=0;
        data[0]=1;
        data[1]=(unsigned char)signal;
        data[2]=(feishu_up?1:0) | (strstr(mc_network_status(),"dns=ok")?2:0);
        data[3]=(unsigned char)seq;
        uint32_t values[]={lwip_htonl((uint32_t)((uint64_t)xTaskGetTickCount()*1000/configTICK_RATE_HZ)),
            lwip_htonl(xPortGetFreeHeapSize()),lwip_htonl(xPortGetMinimumEverFreeHeapSize()),
            lwip_htonl(g_mc_tool_calls),lwip_htonl(g_mc_errors)};
        memcpy(data+4,values,sizeof values);
        if (!tls_write(c,packet,n+24)) break;
        mc_supply_t s;
        supply_snapshot(&s);
        if (s.rev!=last_rev || !(seq%(mc_eco?1:4)) || s.enabled || was_enabled) {
            was_enabled=s.enabled;
            /* Same topic, separate frame. Legacy 24-byte readers skip this one. */
            packet[1]=(unsigned char)(n-2+20);
            data[0]=2;
            data[1]=(unsigned char)(s.mode|(s.enabled<<1));
            data[2]=s.source;
#ifdef MC_VTEST
            data[3]=(unsigned char)(0x80u|s.result);
#else
            data[3]=0;
#endif
            uint32_t ids[]={lwip_htonl(s.rev),lwip_htonl(s.ack)};
            uint16_t limits[]={lwip_htons(s.mv),lwip_htons(s.ma),lwip_htons(s.ovp_mv),lwip_htons(s.ocp_ma)};
            memcpy(data+4,ids,sizeof ids);
            memcpy(data+12,limits,sizeof limits);
            unsigned length=20;
#ifdef MC_VTEST
            if (s.enabled) {
                uint16_t out=lwip_htons((uint16_t)mc_cv_out_mv);
                memcpy(data+20,&out,2);
                length=22;
            }
#endif
            packet[1]=(unsigned char)(n-2+length);
            if (!tls_write(c,packet,n+length)) break;
            packet[1]=(unsigned char)(n-2+24);
            last_rev=s.rev;
        }
        seq++;
        if (xTaskGetTickCount()-ping>=pdMS_TO_TICKS(20000)) {
            ping=xTaskGetTickCount();
            if (!tls_write(c,"\xc0\0",2) || !mq_ack(c,(const unsigned char[]){0xd0,0},2)) break;
            SEGGER_RTT_printf(0,"[MQ] sent=%u mqtt_stack_min_bytes=%u\r\n",seq,
                (unsigned)(uxTaskGetStackHighWaterMark(NULL)*sizeof(StackType_t)));
        }
        vTaskDelay(pdMS_TO_TICKS(mc_eco ? 2000 : 500));
    }
}

static void stream_worker(void *arg)
{
    (void)arg;
    for (;;) {
        while (!stream_enabled) vTaskDelay(pdMS_TO_TICKS(500));
        struct client *c=tls_connect(BROKER_HOST,0);
        if (c) {
            stream_session(c);
            tls_close(c);
        }
        if (stream_enabled) radio_failed=true;
        SEGGER_RTT_WriteString(0,"[MQ] disconnected\r\n");
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
