#include "trng.h"
#include <string.h>

void trng_init(void){
    FCG_Fcg0PeriphClockCmd(FCG0_PERIPH_TRNG, ENABLE);
    TRNG_Init(TRNG_SHIFT_CNT64, TRNG_RELOAD_INIT_VAL_ENABLE);
    TRNG_Cmd(ENABLE);
}

int32_t trng_generate(uint8_t *dst, uint32_t len) {
    uint32_t full = len / sizeof(uint32_t);
    uint32_t rem  = len % sizeof(uint32_t);
    int32_t ret;

    TRNG_Start();
    
    if (full > 0U) {
        ret = TRNG_GenerateRandom((uint32_t *)dst, full);
        if (ret != LL_OK) { return ret; }
    }
    if (rem > 0U) {
        uint32_t tmp = 0U;
        ret = TRNG_GenerateRandom(&tmp, 1U);
        if (ret != LL_OK) { return ret; }
        memcpy(dst + full * sizeof(uint32_t), &tmp, rem);
    }
    return LL_OK;
}
