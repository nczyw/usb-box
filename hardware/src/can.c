#include "can.h"
#include "task_can.h"
#include "usb_box_proto.h"
#include "at24c512.h"
#include "rtthread.h"
#include "task_os_led.h"
#include "crc.h"
#include <string.h>

// 实际字节数 → DLC 值（CAN-FD 允许 0~64，经典 CAN 只允许 0~8）
// -1 表示非法长度（比如 FD 帧 data_len=11，没有对应的 DLC）
static const int8_t can_size_to_dlc_data[65] = {
    // idx  0  1  2  3  4  5  6  7  8
           0, 1, 2, 3, 4, 5, 6, 7, 8,
    // idx  9 10 11
          -1,-1,-1,
    // idx 12
           9,
    // idx 13 14 15
          -1,-1,-1,
    // idx 16
           10,
    // idx 17 18 19
          -1,-1,-1,
    // idx 20
           11,
    // idx 21 22 23
          -1,-1,-1,
    // idx 24
           12,
    // idx 25..31（7 个 -1）
          -1,-1,-1,-1,-1,-1,-1,
    // idx 32
           13,
    // idx 33..47（15 个 -1）
          -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    // idx 48
           14,
    // idx 49..63（15 个 -1）
          -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    // idx 64
           15
};

static const uint8_t can_dlc_to_size_data[16] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8,  // DLC 0~8
    12, 16, 20, 24, 32, 48, 64  // DLC 9~15
};

stc_can_rx_frame_t can_rx_frame[CAN_RX_FRAME_NUM];
volatile uint16_t can_rx_head = 0; // 接收缓存头指针
volatile uint16_t can_rx_tail = 0; // 接收缓存尾指针

volatile uint8_t g_can_err = 0;          // 错误类型
volatile uint16_t g_can_err_cnt = 0;     // 错误计数    

static can_cfg_t g_can_cfg = {0U};
/*
const static char *m_s8ErrorTypeStr[] = {
    "NO error.",
    "Bit Error.",
    "Form Error.",
    "Stuff Error.",
    "ACK Error.",
    "CRC Error.",
    "Other Error.",
    "Error type is NOT defined.",
};
*/
static int32_t can_baud_check(
    const can_baud_cfg_t *pstcBaud,
    uint32_t u32Seg1Max, uint32_t u32Seg2Max,
    uint32_t u32SjwMax, uint32_t u32Gap
);
static int32_t can_clk_src_check(uint8_t u8ClkSrc);
static uint32_t can_id_type_to_ddl(uint8_t u8IdType);
static int32_t can_cfg_check(const can_cfg_t *pstcCfg);
static void can_cfg_default(void);
static void can_clock_config(void);
static void can_pin_config(void);
static void can_init_config(void);
static void can_irq_config(void);
static uint16_t can_cfg_crc16(const uint8_t *data, uint32_t len);

const can_cfg_t *can_cfg_get(void) {
    return &g_can_cfg;
}

int32_t can_cfg_set_all(const can_cfg_t *src){
    // 检查参数是否为空
    if (src == NULL) {
        return LL_ERR_INVD_PARAM;
    }

    // 检查内容合法性
    if (can_cfg_check(src) != LL_OK) {
        return LL_ERR_INVD_PARAM;
    }

    // 复制参数到全局配置
    (void)memcpy(&g_can_cfg, src, sizeof(g_can_cfg));

    // 重置头
    g_can_cfg.magic    = CAN_EEPROM_MAGIC;
    g_can_cfg.version  = CAN_EEPROM_VERSION;
    g_can_cfg.reserved = 0U;

    if (can_cfg_save() != LL_OK) {
        return LL_ERR_INVD_PARAM;
    }
    can_reinit();
    return LL_OK;
}

void can_cfg_set_encrypt(uint8_t enable) {
    g_can_cfg.can_encrypt_enable = (enable != 1U) ? 0U : 1U;
    (void)can_cfg_save();
}

uint8_t can_cfg_get_encrypt(void) {
    return g_can_cfg.can_encrypt_enable;
}

void can_cfg_load(void) {
    can_cfg_t tmp;
    uint16_t crc;
    uint8_t ok = 0U;

    // 读到临时变量, 别污染 g_can_cfg
    if (at24c512_read(CAN_EEPROM_BASE_ADDR, (uint8_t *)&tmp, sizeof(tmp)) == LL_OK) {
        // magic + version
        if ((tmp.magic == CAN_EEPROM_MAGIC) && (tmp.version == CAN_EEPROM_VERSION)) {
            // CRC 覆盖除 crc 字段外的所有字节
            crc = can_cfg_crc16((const uint8_t *)&tmp,
                                (uint32_t)(sizeof(tmp) - sizeof(uint16_t)));
            if (crc == tmp.crc) {
                // 内容校验
                if (can_cfg_check(&tmp) == LL_OK) {
                    g_can_cfg = tmp;   // 全通过 → 缓存到 g_can_cfg
                    ok = 1U;
                }
            }
        }
    }
    // 任何环节失败 → 回退默认 (default 内部已经算好 CRC)
    if (ok == 0U) {
        can_cfg_default();
    }
}

int32_t can_cfg_save(void) {
    can_cfg_t existing;
    int32_t  ret;

    // 强制重设头部 (不管之前是什么, 保证正确)
    g_can_cfg.magic    = CAN_EEPROM_MAGIC;
    g_can_cfg.version  = CAN_EEPROM_VERSION;
    g_can_cfg.reserved = 0U;

    // 算 CRC (覆盖除 crc 字段外的所有字节)
    g_can_cfg.crc = can_cfg_crc16(
        (const uint8_t *)&g_can_cfg,
        (uint32_t)(sizeof(g_can_cfg) - sizeof(uint16_t))
    );

    // 读比较：EEPROM 里已有完全相同的数据则跳过写入，省寿命
    ret = at24c512_read(CAN_EEPROM_BASE_ADDR,
                        (uint8_t *)&existing, sizeof(existing));
    if ((ret == LL_OK) &&
        (memcmp(&g_can_cfg, &existing, sizeof(g_can_cfg)) == 0)) {
        return LL_OK;
    }

    // 读失败或数据不同 -> 真正写入
    return at24c512_write(
        CAN_EEPROM_BASE_ADDR,
        (const uint8_t *)&g_can_cfg,
        sizeof(g_can_cfg)
    );
}

void can_init(void) {
    can_cfg_load();
    can_clock_config();
    can_pin_config();
    can_init_config();
    can_irq_config();
}

void can_reinit(void) {
    can_cfg_load();
    NVIC_DisableIRQ(CAN_INT_IRQn);  // 关中断
    can_rx_head = can_rx_tail = 0;  // 清空接收缓存
    FCG_Fcg1PeriphClockCmd(CAN_PERIPH_CLK, DISABLE);
    //can_clock_config();
    can_init_config();
    //can_irq_config();
}

int8_t can_size_to_dlc(uint8_t size) {
    return can_size_to_dlc_data[size];
}

uint8_t can_dlc_to_size(uint8_t dlc) {
    if (dlc > 15U) return 0U;
    return can_dlc_to_size_data[dlc];
}

int32_t can_tx(const stc_can_tx_frame_t *stc_tx_frame) {

    int32_t i32Ret = LL_OK;
    i32Ret = CAN_FillTxFrame(CAN_UNIT, CAN_TX_BUF_PTB, stc_tx_frame);
    if (i32Ret != LL_OK) {
        return i32Ret;
    }
    CAN_StartTx(CAN_UNIT, CAN_TX_REQ_PTB);
    if (rt_sem_take(can_tx_sem, CAN_TX_TIMEOUT_MS) != RT_EOK) {
       
        can_reinit();
        return LL_ERR_TIMEOUT;
    }
    return i32Ret;
}

// CAN 中断处理函数
void CAN_IRQ_HANDLER(void) {
    uint32_t u32Status;
    stc_can_error_info_t stcErr;
    rt_event_send(os_led_evt, OS_LED_EVT_RX);
    
    u32Status = CAN_GetStatusValue(CAN_UNIT);
    if (u32Status != 0U) {
        CAN_ClearStatus(CAN_UNIT, u32Status);
    }

    if ((u32Status & CAN_FLAG_PTB_TX) != 0U) {
        rt_sem_release(can_tx_sem);
        //DDL_Printf("PTB transmitted.\r\n");
        //m_u8PTBTxFlag = 1U;
    }

    if ((u32Status & CAN_FLAG_RX) != 0U) {
        stc_can_rx_frame_t stc_tmp;
        while(CAN_GetRxFrame(CAN_UNIT, &stc_tmp) == LL_OK) {
            uint16_t next = (uint16_t)((can_rx_head + 1U) % CAN_RX_FRAME_NUM);
            if (next == can_rx_tail) {
                continue;
            }
            can_rx_frame[can_rx_head] = stc_tmp;
            can_rx_head = next;
        }
        rt_sem_release(can_rx_sem);
    }

    if ((u32Status & CAN_FLAG_ERR_INT) != 0U) {
        if ((u32Status & CAN_FLAG_BUS_OFF) != 0U) {
            g_can_err = 0xFFU;        // BusOff
        } else {
            (void)CAN_GetErrorInfo(CAN_UNIT, &stcErr);
            g_can_err = stcErr.u8ErrorType;  // 1~5
        }
        g_can_err_cnt++;
        rt_sem_release(can_err_sem);
    }
    __DSB();  // Arm Errata 838869
}
/**
 * @brief  校验一组波特率参数，取值范围与驱动 IS_CAN_SBT / IS_CAN_FD_SBT / IS_CAN_FD_FBT 一致
 * @param  gap  TimeSeg1 至少比 TimeSeg2 大多少（经典/FD 仲裁段为 2，FD 数据段为 1）
 */
static int32_t can_baud_check(
    const can_baud_cfg_t *pstcBaud,
    uint32_t u32Seg1Max, uint32_t u32Seg2Max,
    uint32_t u32SjwMax, uint32_t u32Gap
) {
    if ((pstcBaud->prescaler < 1U) || (pstcBaud->prescaler > 256U)) {
        return LL_ERR_INVD_PARAM;
    }
    if ((pstcBaud->time_seg1 < 2U) || (pstcBaud->time_seg1 > u32Seg1Max)) {
        return LL_ERR_INVD_PARAM;
    }
    if ((pstcBaud->time_seg2 < 1U) || (pstcBaud->time_seg2 > u32Seg2Max)) {
        return LL_ERR_INVD_PARAM;
    }
    if ((pstcBaud->sjw < 1U) || (pstcBaud->sjw > u32SjwMax)) {
        return LL_ERR_INVD_PARAM;
    }
    if (pstcBaud->time_seg1 < (pstcBaud->time_seg2 + u32Gap)) {
        return LL_ERR_INVD_PARAM;
    }
    if (pstcBaud->time_seg2 < pstcBaud->sjw) {
        return LL_ERR_INVD_PARAM;
    }
    return LL_OK;
}

/* CAN 时钟源直接存 CLK_CANCLK_xxx 枚举值，这里只做合法性检查 */
static int32_t can_clk_src_check(uint8_t u8ClkSrc) {
    switch (u8ClkSrc) {
        case CLK_CANCLK_SYSCLK_DIV2:
        case CLK_CANCLK_SYSCLK_DIV3:
        case CLK_CANCLK_SYSCLK_DIV4:
        case CLK_CANCLK_SYSCLK_DIV5:
        case CLK_CANCLK_SYSCLK_DIV6:
        case CLK_CANCLK_SYSCLK_DIV7:
        case CLK_CANCLK_SYSCLK_DIV8:
        case CLK_CANCLK_PLLQ:
        case CLK_CANCLK_PLLR:
        case CLK_CANCLK_XTAL:
            return LL_OK;
        default:
            return LL_ERR_INVD_PARAM;
    }
}

/* EEPROM 中的 id_type(0=标准帧 1=扩展帧 2=双匹配) -> 驱动枚举 */
static uint32_t can_id_type_to_ddl(uint8_t u8IdType) {
    switch (u8IdType) {
        case 0U:
            return CAN_ID_STD;
        case 1U:
            return CAN_ID_EXT;
        default:
            return CAN_ID_STD_EXT;
    }
}

/* 完整校验一份配置，非法数据直接拒绝，避免带着脏数据去初始化硬件 */
static int32_t can_cfg_check(const can_cfg_t *pstcCfg) {
    uint8_t u8FdEn = (pstcCfg->fd.fd_enable != 0U) ? 1U : 0U;
    uint8_t i;
    
    if (pstcCfg->fd.fd_enable > 1U) {
        return LL_ERR_INVD_PARAM;
    }
    if (pstcCfg->fd.fd_mode > 1U) {
        return LL_ERR_INVD_PARAM;
    }
    if (pstcCfg->fd.tdc_enable > 1U) {
        return LL_ERR_INVD_PARAM;
    }
    if (pstcCfg->work_mode > CAN_WORK_MD_ELB) {
        return LL_ERR_INVD_PARAM;
    }
    if (pstcCfg->filter_count > CAN_FILTER_MAX) {
        return LL_ERR_INVD_PARAM;
    }
    if (can_clk_src_check(pstcCfg->can_clk_src) != LL_OK) {
        return LL_ERR_INVD_PARAM;
    }
    if (pstcCfg->can_encrypt_enable > 1U) {
        return LL_ERR_INVD_PARAM;
    }

    // FD 使能时驱动按 IS_CAN_FD_SBT 校验仲裁段，seg2/sjw 上限比纯经典模式宽
    if (can_baud_check(&pstcCfg->classic, 65U,
                       (u8FdEn != 0U) ? 32U : 8U,
                       (u8FdEn != 0U) ? 16U : 8U, 2U) != LL_OK) {
        return LL_ERR_INVD_PARAM;
    }
    if ((u8FdEn != 0U) && (can_baud_check(&pstcCfg->fd.fast, 17U, 8U, 8U, 1U) != LL_OK)) {
        return LL_ERR_INVD_PARAM;
    }

    for (i = 0U; i < pstcCfg->filter_count; i++) {
        if (pstcCfg->filter[i].id_type > 2U) {
            return LL_ERR_INVD_PARAM;
        }
        // 标准帧 ID 只有 11 bit，扩展帧 ID 只有 29 bit
        if ((pstcCfg->filter[i].id_type != 1U) && (pstcCfg->filter[i].id > 0x7FFUL)) {
            return LL_ERR_INVD_PARAM;
        }
        if ((pstcCfg->filter[i].id_type != 0U) && (pstcCfg->filter[i].id > 0x1FFFFFFFUL)) {
            return LL_ERR_INVD_PARAM;
        }
        if (pstcCfg->filter[i].mask > 0x1FFFFFFFUL) {
            return LL_ERR_INVD_PARAM;
        }
    }
    return LL_OK;
}

/* 全新 EEPROM（全 0xFF）或数据损坏时的默认配置
   CAN 时钟 = SYSCLK 120MHz / 2 = 60MHz
   仲裁段 1Mbps：60MHz / (2 × (24 + 6))，采样点 80%
   FD 数据段 5Mbps：60MHz / (1 × (9 + 3))，采样点 75% */
static void can_cfg_default(void) {
    g_can_cfg = (can_cfg_t){0};

    g_can_cfg.can_clk_src  = CLK_CANCLK_SYSCLK_DIV2;
    g_can_cfg.work_mode    = CAN_WORK_MD_NORMAL;

    /* 默认不过滤：mask 全 1 表示 ID 所有位都不参与比较，标准帧/扩展帧都接收 */
    g_can_cfg.filter_count      = 1U;
    g_can_cfg.filter[0].id       = 0U;
    g_can_cfg.filter[0].mask     = 0x1FFFFFFFUL;
    g_can_cfg.filter[0].id_type  = 2U;

    g_can_cfg.classic.prescaler = 2U;
    g_can_cfg.classic.time_seg1 = 24U;
    g_can_cfg.classic.time_seg2 = 6U;
    g_can_cfg.classic.sjw       = 4U;

    g_can_cfg.fd.fd_enable      = 1U;
    g_can_cfg.fd.fd_mode        = 1U;    // ISO CAN FD
    g_can_cfg.fd.tdc_enable     = 1U;
    g_can_cfg.fd.fast.prescaler = 1U;
    g_can_cfg.fd.fast.time_seg1 = 9U;
    g_can_cfg.fd.fast.time_seg2 = 3U;
    g_can_cfg.fd.fast.sjw       = 3U;

    g_can_cfg.port_mask = PROTO_PORT_USB_MASK;  // 默认只转发给 USB 端口

    g_can_cfg.magic    = CAN_EEPROM_MAGIC;
    g_can_cfg.version  = CAN_EEPROM_VERSION;
    g_can_cfg.reserved = 0U;
    g_can_cfg.crc = can_cfg_crc16(
        (const uint8_t *)&g_can_cfg,
        (uint32_t)(sizeof(g_can_cfg) - sizeof(uint16_t))
    );
}

static void can_clock_config(void) {
    CLK_SetCANClockSrc(CAN_CLK_UNIT, g_can_cfg.can_clk_src);
}

static void can_pin_config(void) {
    GPIO_SetFunc(CAN_TX_PORT, CAN_TX_PIN, CAN_TX_PIN_FUNC);
    GPIO_SetFunc(CAN_RX_PORT, CAN_RX_PIN, CAN_RX_PIN_FUNC);
}

static void can_init_config(void) {
    stc_can_init_t stc_can_init;        // 仲裁CAN配置
    stc_canfd_config_t stc_can_fd;      // CAN-FD 数据段配置
    stc_can_filter_config_t stc_can_filter[CAN_FILTER_MAX];       // 过滤器配置
    uint8_t i = 0U;

    if (can_cfg_check(&g_can_cfg) != LL_OK) {
        while(1);
    }

    (void)CAN_StructInit(&stc_can_init);
    // 仲裁段波特率（经典 CAN 与 CAN-FD 共用 SBT 寄存器）
    stc_can_init.stcBitCfg.u32Prescaler = g_can_cfg.classic.prescaler;
    stc_can_init.stcBitCfg.u32TimeSeg1  = g_can_cfg.classic.time_seg1;
    stc_can_init.stcBitCfg.u32TimeSeg2  = g_can_cfg.classic.time_seg2;
    stc_can_init.stcBitCfg.u32SJW       = g_can_cfg.classic.sjw;
    stc_can_init.u8WorkMode             = g_can_cfg.work_mode;

    // CAN-FD 数据段波特率
    if (g_can_cfg.fd.fd_enable != 0U) {
        (void)CAN_FD_StructInit(&stc_can_fd);
        stc_can_fd.stcBitCfg.u32Prescaler   = g_can_cfg.fd.fast.prescaler;
        stc_can_fd.stcBitCfg.u32TimeSeg1    = g_can_cfg.fd.fast.time_seg1;
        stc_can_fd.stcBitCfg.u32TimeSeg2    = g_can_cfg.fd.fast.time_seg2;
        stc_can_fd.stcBitCfg.u32SJW         = g_can_cfg.fd.fast.sjw;
        stc_can_fd.u8TDC                    = (g_can_cfg.fd.tdc_enable != 0U) ? CAN_FD_TDC_ENABLE : CAN_FD_TDC_DISABLE;
        stc_can_fd.u8SSPOffset              = (uint8_t)g_can_cfg.fd.fast.time_seg1;
        stc_can_fd.u8Mode                   = (g_can_cfg.fd.fd_mode != 0U) ? CAN_FD_MD_ISO : CAN_FD_MD_BOSCH;
        stc_can_init.pstcCanFd = &stc_can_fd;
        
    }

    // 过滤器：前 filter_count 个槽位连续启用 
    for (i = 0U; i < g_can_cfg.filter_count; i++) {
        stc_can_filter[i].u32ID     = g_can_cfg.filter[i].id;
        stc_can_filter[i].u32IDMask = g_can_cfg.filter[i].mask;
        stc_can_filter[i].u32IDType = can_id_type_to_ddl(g_can_cfg.filter[i].id_type);
    }
    if (g_can_cfg.filter_count > 0U) {
        stc_can_init.pstcFilter      = stc_can_filter;
        stc_can_init.u16FilterSelect = (uint16_t)((1UL << g_can_cfg.filter_count) - 1UL);
    } else {
        stc_can_filter[0].u32ID     = 0U;
        stc_can_filter[0].u32IDMask = 0x1FFFFFFFUL;
        stc_can_filter[0].u32IDType = CAN_ID_STD_EXT;
        stc_can_init.pstcFilter      = stc_can_filter;
        stc_can_init.u16FilterSelect = CAN_FILTER1;
    }

    FCG_Fcg1PeriphClockCmd(CAN_PERIPH_CLK, ENABLE);
    CAN_FD_Cmd(CAN_UNIT, ENABLE);
    (void)CAN_Init(CAN_UNIT, &stc_can_init);
    CAN_IntCmd(CAN_UNIT, CAN_INT_ALL, DISABLE);
    CAN_IntCmd(CAN_UNIT, CAN_INT_SEL, ENABLE);
}

static void can_irq_config(void) {
    NVIC_ClearPendingIRQ(CAN_INT_IRQn);
    NVIC_SetPriority(CAN_INT_IRQn, CAN_INT_PRIO);
    NVIC_EnableIRQ(CAN_INT_IRQn);
}
static uint16_t can_cfg_crc16(const uint8_t *data, uint32_t len)
{
    return crc16_calculate(data, len);
}