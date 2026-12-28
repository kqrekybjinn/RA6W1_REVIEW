/* Only the two wake templates go into VEE. The detector is stopped while
 * vk_work holds the encoded record. Part zero is the commit record. */
#include "rm_map_persistant_w.h"
#include "mbedtls/base64.h"

static const char *const wake_keys[]={"MC_WK1_0","MC_WK1_1","MC_WK1_2","MC_WK1_3"};
enum { WAKE_CHUNK=784, WAKE_BYTES=2+2*VK_FRAMES*VK_COEFFS };
_Static_assert(4*((WAKE_BYTES+2)/3)<4*WAKE_CHUNK && 4*WAKE_CHUNK<sizeof vk_work,
               "wake record does not fit");

static bool wake_save(const vk_model_t *model)
{
    const vk_phrase_t *p=model->ref[VK_WAKE];
    uint8_t bytes[WAKE_BYTES]={(uint8_t)p[0].n,(uint8_t)p[1].n};
    size_t n=2;
    for (unsigned i=0;i<2;i++) {
        size_t len=p[i].n*VK_COEFFS;
        memcpy(bytes+n,p[i].frame,len);
        n+=len;
    }
    unsigned char *encoded=(unsigned char *)&vk_work;
    size_t used;
    if (mbedtls_base64_encode(encoded,sizeof vk_work,&used,bytes,n)) return false;
    /* Length is 4 mod 16, so the last part is always shorter than WAKE_CHUNK. */
    for (int i=(int)(used/WAKE_CHUNK);i>=0;i--) {
        char *part=(char *)encoded+i*WAKE_CHUNK;
        part[WAKE_CHUNK]=0;
        fsp_err_t r=RM_MAP_PERSISTANT_W_Write_STRING(RM_MAP_PERSISTANT_W_get_ctrl(),
                                                     ENV_GROUP_APPCFG,wake_keys[i],part);
        char *stored;
        if (r==FSP_SUCCESS)
            r=RM_MAP_PERSISTANT_W_Read_STRING(RM_MAP_PERSISTANT_W_get_ctrl(),
                                              ENV_GROUP_APPCFG,wake_keys[i],&stored);
        if (r!=FSP_SUCCESS || strcmp(part,stored)) {
            SEGGER_RTT_printf(0,"[VOICE] save part=%d rc=%d\r\n",i,(int)r);
            return false;
        }
    }
    SEGGER_RTT_printf(0,"[VOICE] wake saved frames=%u/%u\r\n",p[0].n,p[1].n);
    return true;
}

static bool wake_load(vk_model_t *model)
{
    unsigned char *encoded=(unsigned char *)&vk_work;
    size_t used=0;
    for (unsigned i=0;i<4;i++) {
        char *part;
        fsp_err_t r=RM_MAP_PERSISTANT_W_Read_STRING(RM_MAP_PERSISTANT_W_get_ctrl(),
                                                    ENV_GROUP_APPCFG,wake_keys[i],&part);
        if (!i && r==FSP_ERR_NOT_FOUND) return false;
        if (r!=FSP_SUCCESS) {
            SEGGER_RTT_printf(0,"[VOICE] read part=%u rc=%d\r\n",i,(int)r);
            return false;
        }
        size_t n=strnlen(part,WAKE_CHUNK+1);
        if (!n || n>WAKE_CHUNK) goto invalid;
        memcpy(encoded+used,part,n);
        used+=n;
        if (n<WAKE_CHUNK) break;
    }
    uint8_t bytes[WAKE_BYTES];
    size_t size;
    if (mbedtls_base64_decode(bytes,sizeof bytes,&size,encoded,used) || size<2 ||
        bytes[0]<10 || bytes[0]>VK_FRAMES || bytes[1]<10 || bytes[1]>VK_FRAMES ||
        size!=2u+(bytes[0]+bytes[1])*VK_COEFFS) goto invalid;
    size_t offset=2;
    for (unsigned i=0;i<2;i++) {
        vk_phrase_t *p=&model->ref[VK_WAKE][i];
        p->n=bytes[i];
        memcpy(p->frame,bytes+offset,p->n*VK_COEFFS);
        offset+=p->n*VK_COEFFS;
    }
    model->count[VK_WAKE]=2;
    mc_write("[VOICE] wake restored 2/2\r\n");
    return true;
invalid:
    mc_write("[VOICE] invalid wake record\r\n");
    return false;
}

static bool wake_clear(void)
{
    for (unsigned i=0;i<4;i++) {
        fsp_err_t r=RM_MAP_PERSISTANT_W_Erase(RM_MAP_PERSISTANT_W_get_ctrl(),ENV_GROUP_APPCFG,wake_keys[i]);
        if (r!=FSP_SUCCESS) {
            SEGGER_RTT_printf(0,"[VOICE] clear part=%u rc=%d\r\n",i,(int)r);
            return false;
        }
    }
    return true;
}
