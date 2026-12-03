#include "crc.h"
#include "hc32_ll_crc.h"
#include "hc32_ll_fcg.h"

/**
 * @brief  CRC模块初始化
 * @note   使能CRC时钟即可, 协议选择在具体计算函数中处理
 */
void crc_init(void)
{
    // 使能 CRC 模块时钟
    FCG_Fcg0PeriphClockCmd(FCG0_PERIPH_CRC, ENABLE);
}

/**
 * @brief  计算 CRC16 值
 * @param  pu8Data    数据指针
 * @param  u32Len     数据长度(字节)
 * @return CRC16 校验值
 */
uint16_t crc16_calculate(const uint8_t *pu8Data, uint32_t u32Len)
{
    stc_crc_init_t stcCrcInit;
    uint16_t u16Crc;

    // 初始化 CRC16 协议
    stcCrcInit.u32Protocol = CRC_CRC16;
    stcCrcInit.u32InitValue = CRC16_INIT_VALUE;
    CRC_Init(&stcCrcInit);

    // 计算
    CRC_CRC16_Calculate(CRC16_INIT_VALUE, CRC_DATA_WIDTH_8BIT, pu8Data, u32Len, &u16Crc);

    return u16Crc;
}

/**
 * @brief  计算 CRC32 值
 * @param  pu8Data    数据指针
 * @param  u32Len     数据长度(字节)
 * @return CRC32 校验值
 */
uint32_t crc32_calculate(const uint8_t *pu8Data, uint32_t u32Len)
{
    stc_crc_init_t stcCrcInit;
    uint32_t u32Crc;

    // 初始化 CRC32 协议
    stcCrcInit.u32Protocol = CRC_CRC32;
    stcCrcInit.u32InitValue = CRC32_INIT_VALUE;
    CRC_Init(&stcCrcInit);

    // 计算
    CRC_CRC32_Calculate(CRC32_INIT_VALUE, CRC_DATA_WIDTH_8BIT, pu8Data, u32Len, &u32Crc);

    return u32Crc;
}

/**
 * @brief  硬件自动比对 CRC16
 * @param  pu8Data       数据指针
 * @param  u32Len        数据长度(字节)
 * @param  u16ExpectCrc  期望的 CRC16 值(接收到的)
 * @return SET 匹配 / RESET 不匹配
 */
en_flag_status_t crc16_check(const uint8_t *pu8Data, uint32_t u32Len, uint16_t u16ExpectCrc) {
    stc_crc_init_t stcCrcInit;

    // 初始化 CRC16 协议
    stcCrcInit.u32Protocol = CRC_CRC16;
    stcCrcInit.u32InitValue = CRC16_INIT_VALUE;
    CRC_Init(&stcCrcInit);

    // 硬件自动比对
    return CRC_CRC16_CheckData(CRC16_INIT_VALUE, CRC_DATA_WIDTH_8BIT, pu8Data, u32Len, u16ExpectCrc);
}

/**
 * @brief  硬件自动比对 CRC32
 * @param  pu8Data       数据指针
 * @param  u32Len        数据长度(字节)
 * @param  u32ExpectCrc  期望的 CRC32 值(接收到的)
 * @return SET 匹配 / RESET 不匹配
 */
en_flag_status_t crc32_check(const uint8_t *pu8Data, uint32_t u32Len, uint32_t u32ExpectCrc) {
    stc_crc_init_t stcCrcInit;

    // 初始化 CRC32 协议
    stcCrcInit.u32Protocol = CRC_CRC32;
    stcCrcInit.u32InitValue = CRC32_INIT_VALUE;
    CRC_Init(&stcCrcInit);

    // 硬件自动比对
    return CRC_CRC32_CheckData(CRC32_INIT_VALUE, CRC_DATA_WIDTH_8BIT, pu8Data, u32Len, u32ExpectCrc);
}
