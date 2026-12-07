#include "task_usb.h"
#include "task_os_led.h"
#include "mygpio.h"
#include "usb_dev_core.h"
#include "usb_dev_desc.h"
#include "usb_dev_user.h"
#include "usb_dev_winusb_class.h"
#include "usb_box_proto.h"
#include "can.h"
#include "aes.h"
#include "trng.h"
#include "hc32_ll_aes_ex.h"
#include "mysys.h"
#include <string.h>

// USB 设备实例(usb_bsp.c / usb_dev_user.c 里以 extern 引用)
usb_core_instance usb_dev;

static void task_usb_rx_entry(void *parameter);
static void usb_reply_ack(uint8_t port, uint8_t type, usb_err_t err);
static void handle_forward_data(const uint8_t *frame);
static void handle_can(const uint8_t *frame);
static void handle_usb(const uint8_t *frame);

void task_usb_init(void) {
    stc_usb_port_identify stcPortIdentify;
    stcPortIdentify.u8CoreID = USBFS_CORE_ID;
    usb_desc_cfg_load(); // 先读 EEPROM 里的描述符字符串到 RAM(USB 枚举前，getter 只读 RAM)
    usb_dev_init(&usb_dev, &stcPortIdentify, &user_desc, &class_winusb_cbk, &user_cb);
#if 0
    rt_sem_t sem = RT_NULL;
    do {
        sem = usb_dev_winusb_get_rx_sem();
        if (sem == RT_NULL) {
            rt_thread_mdelay(10);
        }
    } while (sem == RT_NULL);
#endif
    rt_thread_t t = rt_thread_create(
        "usb_rx",
        task_usb_rx_entry,
        RT_NULL,
        USB_RX_STACK_SIZE,
        USB_RX_PRIORITY,
        USB_RX_TIMESLICE
    );
    if (t == RT_NULL) {
        OS_LED_ON();
        while (1);
    }
    rt_thread_startup(t);
}

static void task_usb_rx_entry(void *parameter) {
    RT_UNUSED(parameter);
  
#if 1
    rt_sem_t sem = RT_NULL;
    do {
        sem = usb_dev_winusb_get_rx_sem();
        if (sem == RT_NULL) {
            rt_thread_mdelay(10);
        }
    } while (sem == RT_NULL);
#else
    rt_sem_t sem = usb_dev_winusb_get_rx_sem();
#endif
    // 从硬件层拿 getter 指针（USB ISR 只通过这些接口操作 ring）
    uint8_t            *ring    = usb_dev_winusb_get_ring();
    uint16_t            rsize   = usb_dev_winusb_get_ring_size();
    volatile uint16_t  *head_p  = usb_dev_winusb_get_ring_head();
    volatile uint16_t  *tail_p  = usb_dev_winusb_get_ring_tail();

    static uint8_t frame[USB_PROTO_FRAME_MAX];
    static uint8_t linear[USB_RING_SIZE];
    while (1) {
        rt_sem_take(sem, RT_WAITING_FOREVER);
        rt_event_send(os_led_evt, OS_LED_EVT_RX);
        uint16_t h = *head_p;
        uint16_t t = *tail_p;
        uint16_t avail = (uint16_t)((h - t + rsize) % rsize);
        if (avail == 0U) {
            continue;
        }

        // 把环形 ring 线性化到 linear[]
        for (uint16_t i = 0U; i < avail; ++i) {
            linear[i] = ring[(t + i) % rsize];
        }

        // 执行解析
        uint16_t offset = 0U;
        while (offset < avail) {
            int32_t fl = usb_proto_parse(linear + offset, avail - offset, frame);
            if (fl <= 0) {
                break;      // 帧不完整 
            }
            uint8_t port_mask = frame[USB_PROTO_OFFSET_PORT];
            uint8_t type      = frame[USB_PROTO_OFFSET_TYPE];
            // 防止 port_mask 为 0时, 没有转发目标
            if (port_mask == 0U) {
                usb_reply_ack(PROTO_PORT_USB_MASK, frame[USB_PROTO_OFFSET_TYPE], USB_ERR_PARAM);
            } else if (type >= MULTI_PORT_ADDR_BASE){
                handle_forward_data(frame);
            } else if (port_mask == PROTO_PORT_USB_MASK){
                handle_usb(frame);
            } else if (port_mask == PROTO_PORT_CAN_MASK){
                handle_can(frame);
            } else {
                // 命令类 type 却带了多 port mask -> 非法,拒绝
                usb_reply_ack(port_mask, type, USB_ERR_PARAM); // 非法指令
            }


            // 推进 tail 和 offset
            *tail_p = (uint16_t)((t + fl) % rsize);
            t = *tail_p;    //更新 t, 避免下一次 offset 算错
            offset += (uint16_t)fl;
        }
    }
}

/* 统一发 1B ACK, 所有命令都有响应, 避免静默 return */
static void usb_reply_ack(uint8_t port, uint8_t type, usb_err_t err) {
    uint8_t buf[USB_PROTO_FRAME_MAX];
    uint16_t fl = usb_proto_build(port, type, (const uint8_t *)&err, 1U, buf);
    if (fl > 0U) usb_dev_winusb_send(buf, fl);
}

static void handle_forward_data(const uint8_t *frame) {
    uint8_t  type      = frame[2];
    uint16_t plen      = (uint16_t)frame[3] | ((uint16_t)frame[4] << 8);
    uint8_t  port_mask = frame[USB_PROTO_OFFSET_PORT];
    const uint8_t *payload = frame + USB_PROTO_OFFSET_HDR;

    switch (type) {
        case TYPE_TX_DATA: {
            // payload 合法性校验
            if (plen < 6U) { 
                usb_reply_ack(port_mask, type, USB_ERR_LENGTH); 
                return; 
            }
            uint8_t flags    = payload[4];
            uint8_t data_len = payload[5];
            if (plen != (uint16_t)(6U + data_len)) { 
                usb_reply_ack(port_mask, type, USB_ERR_LENGTH); 
                return; 
            }

            // 按 port_mask 每个 bit 分发
            uint8_t busy_mask = 0U;

            if (port_mask & PROTO_PORT_CAN_MASK) {
                // CAN 发送
                uint32_t fdf = (flags & 0x04U) ? 1U : 0U;
                int8_t dlc_val;
                if (fdf) {
                    if (data_len > 64U) { 
                        usb_reply_ack(port_mask, type, USB_ERR_PARAM); 
                        return; 
                    }
                    dlc_val = can_size_to_dlc(data_len);
                } else {
                    if (data_len > 8U) { 
                        usb_reply_ack(port_mask, type, USB_ERR_PARAM); 
                        return; 
                    }
                    dlc_val = (int8_t)data_len;
                }
                if (dlc_val < 0) { 
                    usb_reply_ack(port_mask, type, USB_ERR_PARAM); 
                    return; 
                }

                stc_can_tx_frame_t tx;
                (void)memset(&tx, 0, sizeof(tx));
                tx.u32ID = (uint32_t)payload[0]
                         | ((uint32_t)payload[1] << 8)
                         | ((uint32_t)payload[2] << 16)
                         | ((uint32_t)payload[3] << 24);
                tx.IDE = (flags & 0x01U) ? 1U : 0U;
                tx.RTR = (flags & 0x02U) ? 1U : 0U;
                tx.FDF = fdf;
                tx.BRS = (flags & 0x08U) ? 1U : 0U;
                tx.DLC = (uint32_t)dlc_val;

                if (can_cfg_get_encrypt()) {
                    aes_encrypt_decrypt(payload + 6, tx.au8Data, AES_EX_DIR_ENCRYPT, data_len);
                } else {
                    (void)memcpy(tx.au8Data, payload + 6, data_len);
                }
                (void)can_tx(&tx);
                busy_mask |= PROTO_PORT_CAN_MASK;
            }

            if (port_mask & PROTO_PORT_RS232_1_MASK) {
                // TODO: RS232_1 透传发送
                busy_mask |= PROTO_PORT_RS232_1_MASK;
            }

            if (port_mask & PROTO_PORT_RS232_2_MASK) {
                // TODO: RS232_2 透传发送
                busy_mask |= PROTO_PORT_RS232_2_MASK;
            }

            if (port_mask & PROTO_PORT_RS485_MASK) {
                // TODO: RS485 透传发送
                busy_mask |= PROTO_PORT_RS485_MASK;
            }

            if (port_mask & PROTO_PORT_LIN_MASK) {
                // TODO: LIN 透传发送
                busy_mask |= PROTO_PORT_LIN_MASK;
            }

            if (port_mask & PROTO_PORT_SPI_MASK) {
                // TODO: SPI 透传发送
                busy_mask |= PROTO_PORT_SPI_MASK;
            }

            if (port_mask & PROTO_PORT_I2C_MASK) {
                // TODO: I2C 透传发送
                busy_mask |= PROTO_PORT_I2C_MASK;
            }

            // --- 有未实现的 port bit → 报错 ---
            if (busy_mask != port_mask) {
                usb_reply_ack(port_mask, type, USB_ERR_NOT_IMPL);
            }
            break;
        }

        default:
            usb_reply_ack(port_mask, type, USB_ERR_UNKNOWN_TYPE);
            break;
    }
}

static void handle_can(const uint8_t *frame) {

    uint8_t type = frame[2];
    uint16_t plen = (uint16_t)frame[3] | ((uint16_t)frame[4] << 8);

    const uint8_t *payload = frame + USB_PROTO_OFFSET_HDR;

    switch (type) {
        case CAN_TYPE_GET_CFG: {
            if (plen != 0U) { 
                usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_LENGTH); 
                return; 
            }
            uint8_t reply[USB_PROTO_FRAME_MAX];
            uint16_t fl = usb_proto_build(
                PROTO_PORT_CAN_MASK, type,
                (const uint8_t *)can_cfg_get(), sizeof(can_cfg_t), reply
            );
            if (fl > 0U) usb_dev_winusb_send(reply, fl);
            break;
        }
        case CAN_TYPE_SET_CFG: {
            if (plen != sizeof(can_cfg_t)) { 
                usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_LENGTH); 
                return; 
            }
            int32_t ret = can_cfg_set_all((const can_cfg_t *)payload);
            usb_err_t err;
            if (ret == LL_OK) {
                err = USB_ERR_OK;
            } else if (ret == LL_ERR_INVD_PARAM) {
                err = USB_ERR_PARAM;    // can_cfg_check 失败
            } else {
                err = USB_ERR_HW;        // EEPROM 写失败
            }
            usb_reply_ack(PROTO_PORT_CAN_MASK, type, err);
            break;
        }
        case CAN_TYPE_SET_ENCRYPT: {
            if (plen != 1U) { 
                usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_LENGTH); 
                return; 
            }
            can_cfg_set_encrypt(payload[0]);
            usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_OK);
            break;
        }
        case CAN_TYPE_SET_REINIT: {
            if (plen != 0U) { 
                usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_LENGTH); 
                return; 
            }
            can_reinit();
            usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_OK);
            break;
        }
        case CAN_TYPE_TX_IV: {
            if (plen != 0U) { 
                usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_LENGTH); 
                return; 
            }
            uint8_t *iv = get_aes_iv();
            if (iv == NULL) { 
                usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_NO_IV); 
                return; 
            }

            stc_can_tx_frame_t tx;
            (void)memset(&tx, 0, sizeof(tx));
            tx.u32ID = CAN_BROADCAST_IV_ID;
            tx.IDE   = 0U;
            tx.RTR   = 0U;
            tx.FDF   = 1U;
            tx.BRS   = 0U;
            tx.DLC   = 10U;
            (void)memcpy(tx.au8Data, iv, AES_IV_SIZE);
            (void)can_tx(&tx);
            break;
        }
        case TYPE_TX_DATA: {
            if (plen < 6U) { 
                usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_LENGTH); 
                return; 
            }
            uint8_t flags = payload[4];
            uint8_t data_len = payload[5];
            if (plen != (uint16_t)(6U + data_len)) { 
                usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_LENGTH); 
                return; 
            }

            uint32_t fdf = (flags & 0x04U) ? 1U : 0U;
            int8_t dlc_val;
            if (fdf) {
                if (data_len > 64U) { 
                    usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_PARAM); 
                    return; 
                }
                dlc_val = can_size_to_dlc(data_len);
            } else {
                if (data_len > 8U) { 
                    usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_PARAM); 
                    return; 
                }
                dlc_val = (int8_t)data_len;
            }
            if (dlc_val < 0) { 
                usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_PARAM); 
                return; 
            }

            stc_can_tx_frame_t tx;
            (void)memset(&tx, 0, sizeof(tx));
            tx.u32ID = (uint32_t)payload[0]
                     | ((uint32_t)payload[1] << 8)
                     | ((uint32_t)payload[2] << 16)
                     | ((uint32_t)payload[3] << 24);
            tx.IDE = (flags & 0x01U) ? 1U : 0U;
            tx.RTR = (flags & 0x02U) ? 1U : 0U;
            tx.FDF = fdf;
            tx.BRS = (flags & 0x08U) ? 1U : 0U;
            tx.DLC = (uint32_t)dlc_val;

            if (can_cfg_get_encrypt()) {
                aes_encrypt_decrypt(payload + 6, tx.au8Data, AES_EX_DIR_ENCRYPT, data_len);
            } else {
                (void)memcpy(tx.au8Data, payload + 6, data_len);
            }
            (void)can_tx(&tx);
            break;
        }
        default:
            usb_reply_ack(PROTO_PORT_CAN_MASK, type, USB_ERR_UNKNOWN_TYPE);
            break;
    }
}

static void handle_usb(const uint8_t *frame) {
    uint8_t type = frame[2];
    uint16_t plen = (uint16_t)frame[3] | ((uint16_t)frame[4] << 8);
    switch (type) {
        case USB_TYPE_GET_INFO: {
            if (plen != 0U) { 
                usb_reply_ack(PROTO_PORT_USB_MASK, type, USB_ERR_LENGTH); 
                break; 
            }
            uint32_t ver = version_get();
            uint8_t inf[4U + sizeof(usb_desc_cfg_t)];
            inf[0] = (uint8_t)(ver & 0xFFU);
            inf[1] = (uint8_t)((ver >> 8) & 0xFFU);
            inf[2] = (uint8_t)((ver >> 16) & 0xFFU);
            inf[3] = (uint8_t)((ver >> 24) & 0xFFU);
            memcpy(inf + 4U, usb_desc_cfg_get(), sizeof(usb_desc_cfg_t));
            uint8_t reply[USB_PROTO_FRAME_MAX];
            uint16_t fl = usb_proto_build(PROTO_PORT_USB_MASK, USB_TYPE_GET_INFO, inf, sizeof(inf), reply);
            if (fl > 0) usb_dev_winusb_send(reply, fl);
            break;
        }
        case USB_TYPE_SET_DESC_CFG: {
            if (plen < sizeof(usb_desc_cfg_t)) { 
                usb_reply_ack(PROTO_PORT_USB_MASK, type, USB_ERR_LENGTH); 
                break; 
            }
            int32_t ret = usb_desc_cfg_set_all((const usb_desc_cfg_t *)(frame + USB_PROTO_OFFSET_HDR));
            usb_err_t err = (ret == LL_OK) ? USB_ERR_OK : USB_ERR_PARAM;   // desc_cfg_check 失败
            usb_reply_ack(PROTO_PORT_USB_MASK, type, err);
            break;
        }
        case USB_TYPE_REBOOT: {
            if (plen != 0U) { 
                usb_reply_ack(PROTO_PORT_USB_MASK, type, USB_ERR_LENGTH); 
                break; 
            }
            usb_reply_ack(PROTO_PORT_USB_MASK, type, USB_ERR_OK);
            rt_thread_mdelay(20);
            NVIC_SystemReset();
            break;
        }
        case USB_TYPE_CREATE_IV: {
            if (plen != 0U) { 
                usb_reply_ack(PROTO_PORT_USB_MASK, type, USB_ERR_LENGTH); 
                break; 
            }
            uint8_t iv[AES_IV_SIZE];
            trng_generate(iv, AES_IV_SIZE);
            set_aes_iv(iv);
            usb_reply_ack(PROTO_PORT_USB_MASK, type, USB_ERR_OK);
            break;
        }
        case USB_TYPE_SET_AES_KEY: {
            if (plen != AES_KEY_SIZE_16BYTE) { 
                usb_reply_ack(PROTO_PORT_USB_MASK, type, USB_ERR_LENGTH); 
                break; 
            }
            int32_t ret = set_aes_key((const uint8_t *)(frame + USB_PROTO_OFFSET_HDR));
            usb_reply_ack(PROTO_PORT_USB_MASK, type, (ret == LL_OK) ? USB_ERR_OK : USB_ERR_PARAM);
            break;
        }
        default:
            usb_reply_ack(PROTO_PORT_USB_MASK, type, USB_ERR_UNKNOWN_TYPE);
            break;
    }
}