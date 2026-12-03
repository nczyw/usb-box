#ifndef CRC_H
#define CRC_H

#include "hc32_ll_def.h"

/* CRC16 和 CRC32 的默认初始值 */
#define CRC16_INIT_VALUE                (0xFFFFU)
#define CRC32_INIT_VALUE                (0xFFFFFFFFUL)

/**
 * @brief  CRC模块初始化(只调用一次)
 * @note   使能CRC时钟即可, 协议选择在具体计算函数中处理
 */
void crc_init(void);

/**
 * @brief  计算 CRC16 值
 * @param  pu8Data    数据指针
 * @param  u32Len     数据长度(字节)
 * @return CRC16 校验值
 */
uint16_t crc16_calculate(const uint8_t *pu8Data, uint32_t u32Len);

/**
 * @brief  计算 CRC32 值
 * @param  pu8Data    数据指针
 * @param  u32Len     数据长度(字节)
 * @return CRC32 校验值
 */
uint32_t crc32_calculate(const uint8_t *pu8Data, uint32_t u32Len);

/**
 * @brief  硬件自动比对 CRC16
 * @param  pu8Data       数据指针
 * @param  u32Len        数据长度(字节)
 * @param  u16ExpectCrc  期望的 CRC16 值(接收到的)
 * @return SET 匹配 / RESET 不匹配
 */
en_flag_status_t crc16_check(const uint8_t *pu8Data, uint32_t u32Len, uint16_t u16ExpectCrc);

/**
 * @brief  硬件自动比对 CRC32
 * @param  pu8Data       数据指针
 * @param  u32Len        数据长度(字节)
 * @param  u32ExpectCrc  期望的 CRC32 值(接收到的)
 * @return SET 匹配 / RESET 不匹配
 */
en_flag_status_t crc32_check(const uint8_t *pu8Data, uint32_t u32Len, uint32_t u32ExpectCrc);

#endif
