#include "aes.h"
#include "hc32_ll_aes_ex.h"
#include "hc32_ll.h"
#include <string.h>

static int32_t efm_flash_write(
    uint32_t addr,
    const uint8_t *buf,
    uint32_t len
);

static uint8_t aes_current_iv[AES_IV_SIZE] = {
    0x00, 0x01, 0x02, 0x03,
    0x04, 0x05, 0x06, 0x07,
    0x08, 0x09, 0x0A, 0x0B,
    0x0C, 0x0D, 0x0E, 0x0F
};

static int32_t efm_flash_write(
    uint32_t addr,
    const uint8_t *buf,
    uint32_t len
) {
    if ((buf == NULL) || (len == 0U)) {
        return LL_ERR_INVD_PARAM;
    }
    if ((addr % 4U) != 0U) {
        return LL_ERR_ADDR_ALIGN;
    }

    // 解锁外设寄存器(访问 CM_EFM 寄存器前必须调)
    LL_PERIPH_WE(LL_PERIPH_EFM);

    // 等 Flash0 和 Flash1 都 ready(双 Flash 架构)
    en_int_status_t flag0, flag1;
    do {
        flag0 = EFM_GetStatus(EFM_FLAG_RDY);
        flag1 = EFM_GetStatus(EFM_FLAG_RDY1);
    } while ((SET != flag0) || (SET != flag1));

    // 解锁 Flash 写控制器(写 Flash 内容前必须调)
    EFM_FWMC_Cmd(ENABLE);

#if 1
    // 从 addr 开始读 len 字节, 必须全 0xFF 才允许写
    const uint8_t *p = (const uint8_t *)addr;
    for (uint32_t i = 0U; i < len; i++) {
        if (p[i] != 0xFFU) {
            // 区域已被写过, OTP 拒绝
            EFM_FWMC_Cmd(DISABLE);       // 对称锁回
            LL_PERIPH_WP(LL_PERIPH_EFM);
            return LL_ERR;
        }
    }
#else
    // 擦除 target sector(8KB, 会把 addr 对齐到 sector 起始)
    uint32_t sector_addr = addr & ~((uint32_t)EFM_SECTOR_SIZE - 1UL);
    int32_t ret = EFM_SectorErase(sector_addr);
    if (LL_OK != ret) {
        EFM_FWMC_Cmd(DISABLE);
        LL_PERIPH_WP(LL_PERIPH_EFM);
        return ret;
    }
#endif
    // 写入(可以一次写任意字节数,内部按 word 处理)
    int32_t ret = EFM_Program(addr, buf, len);
    if (LL_OK != ret) {
        EFM_FWMC_Cmd(DISABLE);
        LL_PERIPH_WP(LL_PERIPH_EFM);
        return ret;
    }

    // 锁回写控制器
    EFM_FWMC_Cmd(DISABLE);

    // 锁回外设寄存器
    LL_PERIPH_WP(LL_PERIPH_EFM);

    return LL_OK;
}

void aes_init(void){
    FCG_Fcg0PeriphClockCmd(PWC_FCG0_AES, ENABLE);
}

uint8_t *get_aes_iv(void) {
    return aes_current_iv;
}

void set_aes_iv(uint8_t *iv)
{
    memcpy(aes_current_iv, iv, AES_IV_SIZE);
}

int32_t set_aes_key(const uint8_t *key) {
    if (key == NULL) {
        return LL_ERR_INVD_PARAM;
    }
    return efm_flash_write(RESERVED_CFG_ADDR, key, AES_KEY_SIZE_16BYTE);
}

uint32_t aes_encrypt_decrypt(
    const uint8_t *src, 
    uint8_t *dst, 
    uint8_t dir,
    uint32_t len
) {
    stc_aes_ctx_t ctx;
    uint32_t actual_len = 0U;
    uint32_t final_len = 0U;
    AES_Init_Ex(
        &ctx,
        AES_EX_MODE_CTR,
        dir,
        (const uint8_t *) RESERVED_CFG_ADDR,
        AES_KEY_SIZE_16BYTE,
        aes_current_iv
    );
    AES_Update_Ex(&ctx, src, len, dst, &actual_len);
    AES_Final_Ex(&ctx, dst + actual_len, &final_len);
    return actual_len + final_len;
}
