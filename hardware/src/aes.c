#include "aes.h"
#include "hc32_ll_aes_ex.h"
#include "hc32_ll.h"
#include "flash.h"
#include <string.h>

static int32_t efm_flash_write(
    uint32_t addr,
    const uint8_t *buf,
    uint32_t len
);

static uint8_t aes_current_iv[AES_IV_SIZE] = {0};
static const uint8_t kZeroIv[AES_IV_SIZE] = {0};  // memcmp 比较基准, 放 const 区省 RAM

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

    // 解锁 FAPRT (外设寄存器写保护) —— 必须在所有 CM_EFM 寄存器访问前调
    LL_PERIPH_WE(LL_PERIPH_EFM);

    // 等双 Flash 都 ready
    en_int_status_t flag0, flag1;
    do {
        flag0 = EFM_GetStatus(EFM_FLAG_RDY);
        flag1 = EFM_GetStatus(EFM_FLAG_RDY1);
    } while ((SET != flag0) || (SET != flag1));

    // 解锁 FWMC (Flash 写控制器)
    EFM_FWMC_Cmd(ENABLE);

    // 关键: 关闭目标 sector 的 NWPRT 写保护
    // Reset 后所有 sector 都是写保护 (NWPRT=0), 不调这步 EFM_Program 会被硬件静默丢弃!
    uint32_t sector_num = addr / EFM_SECTOR_SIZE;
    (void)EFM_SingleSectorOperateCmd(sector_num, ENABLE);

#if 1
    // OTP 检查: 目标区域必须全 0xFF 才允许写
    const uint8_t *p = (const uint8_t *)addr;
    for (uint32_t i = 0U; i < len; i++) {
        if (p[i] != 0xFFU) {
            EFM_FWMC_Cmd(DISABLE);
            (void)EFM_SingleSectorOperateCmd(sector_num, DISABLE);
            LL_PERIPH_WP(LL_PERIPH_EFM);
            return LL_ERR;
        }
    }
#else
    // 擦除 target sector(8KB, 会把 addr 对齐到 sector 起始)
    int32_t ret = FLASH_EraseSector(addr);
    if (LL_OK != ret) {
        EFM_FWMC_Cmd(DISABLE);
        (void)EFM_SingleSectorOperateCmd(sector_num, DISABLE);
        LL_PERIPH_WP(LL_PERIPH_EFM);
        return ret;
    }
#endif

    // 写入 (一次可写任意字节数, driver 内部按 word 处理)
    int32_t ret = FLASH_WriteData(addr, buf, len);

    // 7) 回读验证 (debug 用, 确认数据真的落到了 Flash)
    if (LL_OK == ret) {
        (void)EFM_CacheRamReset(ENABLE);
        (void)EFM_CacheRamReset(DISABLE);
        const uint8_t *verify = (const uint8_t *)addr;
        for (uint32_t i = 0U; i < len; i++) {
            if (verify[i] != buf[i]) {
                ret = LL_ERR;
                break;
            }
        }
    }

    // 收尾: 锁回, 顺序和官方 efm_base 例程对齐
    EFM_FWMC_Cmd(DISABLE);
    (void)EFM_SingleSectorOperateCmd(sector_num, DISABLE);  // 重新开启写保护
    LL_PERIPH_WP(LL_PERIPH_EFM);

    return ret;
}

void aes_init(void){
    FCG_Fcg0PeriphClockCmd(PWC_FCG0_AES, ENABLE);
}

uint8_t *get_aes_iv(void) {
    // memcmp != 0 表示有非零字节(存在有效 IV), 返回数组地址; 全 0 则返回 NULL
    return (memcmp(aes_current_iv, kZeroIv, AES_IV_SIZE) != 0) ? aes_current_iv : NULL;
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
