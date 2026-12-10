#ifndef USB_BOX_PROTO_H
#define USB_BOX_PROTO_H

#include <stdint.h>

#define USB_PROTO_OFFSET_MAGIC      (0U)
#define USB_PROTO_OFFSET_PORT       (1U)
#define USB_PROTO_OFFSET_TYPE       (2U)
#define USB_PROTO_OFFSET_LEN        (3U)    // 数据长度, uint16_t
#define USB_PROTO_OFFSET_HDR        (5U)

#define USB_PROTO_MAGIC             (0xaau)

#define USB_PROTO_PAYLOAD_MAX       (256U)
#define USB_PROTO_FRAME_MAX         (262U)

#define PROTO_PORT_USB_MASK         (1U << 0)       // bit0: 表示转发给USB
#define PROTO_PORT_CAN_MASK         (1U << 1)       // bit1: 表示转发给CAN
#define PROTO_PORT_RS232_1_MASK     (1U << 2)       // bit2: 表示转发给RS232_1
#define PROTO_PORT_RS232_2_MASK     (1U << 3)       // bit3: 表示转发给RS232_2
#define PROTO_PORT_RS485_MASK       (1U << 4)       // bit4: 表示转发给RS485
#define PROTO_PORT_LIN_MASK         (1U << 5)       // bit5: 表示转发给LIN
#define PROTO_PORT_SPI_MASK         (1U << 6)       // bit6: 表示转发给SPI
#define PROTO_PORT_I2C_MASK         (1U << 7)       // bit7: 表示转发给I2C

/*
// 定义 PORT = USB时的 type
#define USB_TYPE_GET_INFO           (0x00U) // 获取设备信息

#define USB_TYPE_SET_DESC_CFG       (0x10U) // 设置描述符配置
#define USB_TYPE_RESET              (0x11U) // 软件复位
#define USB_TYPE_CREATE_IV          (0x12U) // 创建 AES-CTR IV
#define USB_TYPE_SET_AES_KEY        (0x13U) // 设置 AES Key

// 0x20~0x2F : Flash 读写 (量产工具用)
#define USB_TYPE_FLASH_READ         (0x20U) // 读 Flash 指定地址
#define USB_TYPE_FLASH_WRITE        (0x21U) // 写 Flash (加密 Key 写入用)

// 定义 PORT = CAN时的 type
#define CAN_TYPE_GET_CFG            (0x00U)     // 读 CAN配置

#define CAN_TYPE_SET_CFG            (0x10U)     // 写 CAN配置
#define CAN_TYPE_SET_ENCRYPT        (0x11U)     // 1B 开关 (和 USB 的 RESET 同值, 靠 port 隔离)
#define CAN_TYPE_SET_REINIT         (0x12U)     // 重新初始化 CAN

#define CAN_TYPE_TX_IV              (0x20U)     // USB→CAN 透传 IV(传递IV时, 不加密)
#define CAN_TYPE_RX_EVENT           (0x21U)     // CAN→USB 主动 notify ,报告总线问题
#define CAN_TYPE_TX_DATA            (0x22U)     // USB→CAN 透传 数据 (如果有使能加密, 就要加密发送)
#define CAN_TYPE_RX_DATA            (0x23U)     // CAN→USB 透传 数据 (如果有使能加密, 就要解密接收)
*/

// 命令只支持单个port
//  USB 命令
#define USB_TYPE_GET_INFO           (0x00U)     // 获取固件设备信息
#define USB_TYPE_SET_DESC_CFG       (0x01U)     // 设置固件描述符配置
#define USB_TYPE_SET_AES_KEY        (0x02U)     // 设置 AES Key
#define USB_TYPE_CREATE_IV          (0x03U)     // 创建 AES-CTR IV
#define USB_TYPE_FLASH_READ         (0x04U)     // 读 Flash 指定地址
#define USB_TYPE_FLASH_WRITE        (0x05U)     // 写 Flash 指定地址
#define USB_TYPE_REBOOT             (0x0FU)     // 重启设备

//  CAN 命令
#define CAN_TYPE_GET_CFG            (0x10U)     // 读 CAN配置
#define CAN_TYPE_SET_CFG            (0x11U)     // 写 CAN配置
#define CAN_TYPE_SET_ENCRYPT        (0x12U)     // 设置是否对CAN上的数据进行加密
#define CAN_TYPE_TX_IV              (0x13U)     // CAN 透传 IV(传递IV时, 不加密)
#define CAN_TYPE_SET_REINIT         (0x1FU)     // 重新初始化 CAN

// 事件帧
#define CAN_TYPE_RX_EVENT           (0xE0U)     // CAN 主动 notify ,报告总线问题


// 数据, 允许多个port
#define MULTI_PORT_ADDR_BASE        (0xF0U)     // 允许多个端口的起始地址
#define TYPE_TX_DATA                (0xF0U)     // 透传数据 (如果有使能加密, 就要加密发送)
#define TYPE_RX_DATA                (0xF1U)     // 透传数据 (如果有使能加密, 就要解密接收)

// ---------- 透传数据帧 payload flags 位域定义 ----------
// 位于透传帧 payload[4], 指示该 CAN 帧的仲裁段/数据段属性
#define CAN_FLAG_IDE                (1U << 0)   // 扩展帧标识符 (0=标准 1=扩展)
#define CAN_FLAG_RTR                (1U << 1)   // 远程帧请求 (0=数据帧 1=远程帧)
#define CAN_FLAG_FDF                (1U << 2)   // CAN-FD 格式 (0=经典 CAN 1=CAN-FD)
#define CAN_FLAG_BRS                (1U << 3)   // 波特率切换 (仅 FDF=1 时有效, 0=仲裁段波特率 1=数据段波特率)

// ACK 错误码 —— 所有命令响应 payload[0] 均为此枚举
typedef enum {
    USB_ERR_OK              = 0x00,   // 成功
    USB_ERR_UNKNOWN_TYPE    = 0x01,   // 未知 type (switch default)
    USB_ERR_LENGTH          = 0x02,   // payload 长度不匹配
    USB_ERR_PARAM           = 0x03,   // 参数内容非法 (can_cfg_check 失败等)
    USB_ERR_NO_IV           = 0x04,   // AES IV 未生成, TX_IV 无法发送
    USB_ERR_CAN_BUS         = 0x05,   // CAN 总线层错误 (PTB TX 超时 / BusOff)
    USB_ERR_HW              = 0x06,   // 硬件配置失败 (EEPROM / 描述符校验)
    USB_ERR_NOT_IMPL        = 0x07,   // 端口/命令未实现
} usb_err_t;

uint8_t  usb_proto_crc8(
    const uint8_t *data, 
    uint32_t len
);

uint16_t usb_proto_build(
    uint8_t port_mask, 
    uint8_t type,
    const uint8_t *payload, 
    uint16_t payload_len,
    uint8_t *out_frame
);

int32_t usb_proto_parse(
    const uint8_t *ring,    // 输入字节流
    uint16_t avail,          // 可用字节数
    uint8_t *out_frame      // 输出帧缓冲区
);

#endif