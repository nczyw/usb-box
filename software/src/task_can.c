#include "task_can.h"
#include "can.h"
#include "mygpio.h"
#include "usb_box_proto.h"
#include "usb_dev_winusb_class.h"
#include <string.h>
#include "aes.h"
#include "hc32_ll_aes_ex.h"

rt_sem_t can_tx_sem = RT_NULL;
rt_sem_t can_rx_sem = RT_NULL;
rt_sem_t can_err_sem = RT_NULL;

static void task_can_err_entry(void *parameter);

static void task_can_rx_entry(void *parameter);

void task_can_init(void) {
    
    can_tx_sem = rt_sem_create("can_tx", 0, RT_IPC_FLAG_FIFO);
    if (can_tx_sem == RT_NULL) {
        OS_LED_ON();
        while (1);
    }
    can_rx_sem = rt_sem_create("can_rx", 0, RT_IPC_FLAG_FIFO);
    if (can_rx_sem == RT_NULL) {
        OS_LED_ON();
        while (1);
    }
    can_err_sem = rt_sem_create("can_err", 0, RT_IPC_FLAG_FIFO);
    if (can_err_sem == RT_NULL) {
        OS_LED_ON();
        while (1);
    }
    
    // 运行错误报告线程
    rt_thread_t can_err_handle = rt_thread_create(
        "can_err",
        task_can_err_entry,
        RT_NULL,
        1024,
        30,
        10
    );
    if (can_err_handle == RT_NULL) {
        OS_LED_ON();
        while (1);
    } else {
        rt_thread_startup(can_err_handle);
    }



    rt_thread_t can_rx_handle = rt_thread_create(
        "can_rx", 
        task_can_rx_entry, 
        RT_NULL, 
        CAN_STACK_SIZE, 
        CAN_PRIORITY, 
        CAN_THREAD_TIMESLICE
    );
    if (can_rx_handle == RT_NULL) {
        OS_LED_ON();
        while (1);
    } else {
        can_init();
        rt_thread_startup(can_rx_handle);
    }
}

static void task_can_err_entry(void *parameter) {
    RT_UNUSED(parameter);
    while (1) {
        rt_sem_take(can_err_sem, RT_WAITING_FOREVER);
        uint8_t payload[3] = {
            g_can_err,
            (uint8_t)(g_can_err_cnt & 0xFFU),
            (uint8_t)((g_can_err_cnt >> 8U) & 0xFFU),
        };
        g_can_err = CAN_ERR_NONE;     // 上报完成后, 清除错误码
        g_can_err_cnt = 0U;   // 上报完成后, 清除错误计数

        uint8_t cfg_port = can_cfg_get()->port_mask;    // 读配置的port位图
        // 目前只转发给USB端口,其它端口还没开发, 暂时不实现
        if (usb_dev_winusb_get_rx_sem()) {          // USB驱动已初始化, 才允许转发
            if (cfg_port & PROTO_PORT_USB_MASK) {
                uint8_t buf[USB_PROTO_FRAME_MAX];
                uint16_t fl = usb_proto_build(PROTO_PORT_CAN_MASK, CAN_TYPE_RX_EVENT, payload, 3U, buf);
                (void)usb_dev_winusb_send(buf, fl);
            }
        }
        // 其它端口还没开发, 暂时不实现
    }
}


static void task_can_rx_entry(void *parameter) {
    RT_UNUSED(parameter);
    static uint8_t payload[6 + 64];
    static uint8_t frame[USB_FRAME_MAX];
    while (1) {
        rt_sem_take(can_rx_sem, RT_WAITING_FOREVER);
        while ( can_rx_tail != can_rx_head) {
            stc_can_rx_frame_t stc_frame = can_rx_frame[can_rx_tail];
            can_rx_tail = (uint16_t)((can_rx_tail + 1U) % CAN_RX_FRAME_NUM);

            uint8_t data_len = 0U;
            if (stc_frame.FDF) {
                data_len = can_dlc_to_size(stc_frame.DLC & 0x0F);
            } else {
                data_len = (uint8_t)(stc_frame.DLC & 0x0F);
                if (data_len > 8U) { data_len = 8U; }
            }
            if (stc_frame.RTR) {
                data_len = 0U;   // 远程帧不带数据
            }
            
            // 组装 USB payload: ID LE(4) + flags(1) + data_len(1) + data(N)
            payload[0] = (uint8_t)(stc_frame.u32ID & 0xFFU);
            payload[1] = (uint8_t)((stc_frame.u32ID >> 8) & 0xFFU);
            payload[2] = (uint8_t)((stc_frame.u32ID >> 16) & 0xFFU);
            payload[3] = (uint8_t)((stc_frame.u32ID >> 24) & 0xFFU);
            // CAN 帧属性位域, 宏定义见 usb_box_proto.h CAN_FLAG_*
            payload[4] = (uint8_t)(
                (stc_frame.IDE ? CAN_FLAG_IDE : 0U) |
                (stc_frame.RTR ? CAN_FLAG_RTR : 0U) |
                (stc_frame.FDF ? CAN_FLAG_FDF : 0U) |
                (stc_frame.BRS ? CAN_FLAG_BRS : 0U)
            );
            payload[5] = data_len;
            if (can_cfg_get_encrypt()) {   // 如果数据加了密,要解密
                aes_encrypt_decrypt(stc_frame.au8Data, payload + 6, AES_EX_DIR_DECRYPT, data_len);
            } else {
                memcpy(payload + 6, stc_frame.au8Data, data_len);
            }

            // usb_proto_build 组帧
            uint16_t plen = (uint16_t)(6U + data_len);
            uint8_t cfg_port = can_cfg_get()->port_mask;    // 读配置的port位图
            
            // 目前只转发给USB端口,其它端口还没开发, 暂时不实现
            if (cfg_port & PROTO_PORT_USB_MASK) {
                uint16_t fl = usb_proto_build(PROTO_PORT_CAN_MASK, TYPE_RX_DATA, payload, plen, frame);
                if (fl > 0U) {
                    usb_dev_winusb_send(frame, fl);
                }
            }
            // 其它端口还没开发, 暂时不实现
        }
       
    }
}