/**
 *******************************************************************************
 * @file  usb_dev_winusb_class.c
 * @brief The windows usb device functions.
 @verbatim
   Change Logs:
   Date             Author          Notes
   2024-05-31       CDT             First version
 @endverbatim
 *******************************************************************************
 * Copyright (C) 2022-2025, Xiaohua Semiconductor Co., Ltd. All rights reserved.
 *
 * This software component is licensed by XHSC under BSD 3-Clause license
 * (the "License"); You may not use this file except in compliance with the
 * License. You may obtain a copy of the License at:
 *                    opensource.org/licenses/BSD-3-Clause
 *
 *******************************************************************************
 */

/*******************************************************************************
 * Include files
 ******************************************************************************/
#include "usb_dev_winusb_class.h"
#include "usb_dev_driver.h"
#include "usb_dev_ctrleptrans.h"
#include "usb_dev_stdreq.h"
#include "usb_dev_desc.h"
#include "task_os_led.h"
#include <string.h>

/**
 * @addtogroup LL_USB_LIB
 * @{
 */

/**
 * @addtogroup LL_USB_DEV_CLASS
 * @{
 */

/**
 * @addtogroup LL_USB_WINUSB USB Device WinUSB
 * @{
 */

/*******************************************************************************
 * Local type definitions ('typedef')
 ******************************************************************************/

/*******************************************************************************
 * Local pre-processor symbols/macros ('#define')
 ******************************************************************************/



/*******************************************************************************
 * Local function prototypes ('static')
 ******************************************************************************/
uint8_t *usb_dev_winusb_getcfgdesc(uint16_t *length);
void usb_dev_winusb_getdesc(usb_core_instance *pdev, USB_SETUP_REQ *req);

static void usb_dev_winusb_trigger_send(void);
/*******************************************************************************
 * Global variable definitions (declared in header file with 'extern')
 ******************************************************************************/
usb_dev_class_func  class_winusb_cbk = {
    &usb_dev_winusb_init,
    &usb_dev_winusb_deinit,
    &usb_dev_winusb_setup,
    NULL,
    NULL,
    &usb_dev_winusb_getcfgdesc,
    NULL,
    &usb_dev_winusb_datain,
    &usb_dev_winusb_dataout,
    NULL,
    NULL,
};

/*******************************************************************************
 * Local variable definitions ('static')
 ******************************************************************************/
__USB_ALIGN_BEGIN static uint8_t usb_rx_buffer[WINUSB_XFER_SIZE];
static uint8_t  usb_ring[USB_RING_SIZE];
static volatile uint16_t usb_ring_head = 0U;
static volatile uint16_t usb_ring_tail = 0U;
static rt_sem_t usb_rx_sem = NULL;

/* USB IN transfer status, 0 means can start a IN transfer */
static uint8_t  USB_Tx_State   = 0U;
// IN 方向 TX 队列
#define USB_TX_QUEUE_NUM  8U
static uint8_t  usb_tx_queue[USB_TX_QUEUE_NUM][USB_FRAME_MAX];
static uint16_t usb_tx_len[USB_TX_QUEUE_NUM];
static volatile uint8_t usb_tx_head = 0U;
static volatile uint8_t usb_tx_tail = 0U;
static volatile uint8_t usb_tx_busy  = 0U;     // 0=空闲 1=发数据中 2=发ZLP中
static volatile uint8_t usb_tx_need_zlp = 0U;  // 当前帧发完后是否要补 ZLP

__USB_ALIGN_BEGIN static uint8_t usb_dev_winusb_cfgdesc[USB_WINUSB_CONFIG_DESC_SIZ] = {
    0x09,
    USB_CFG_DESCRIPTOR_TYPE,
    0x20,   /* wTotalLength:no of returned bytes */
    0x00,
    0x01,   /* bNumInterfaces: 1 interface for WinUSB */
    0x01,   /* bConfigurationValue: Configuration value */
    0x00,   /* iConfiguration: Index of string descriptor describing the configuration */
    0x80,   /* bmAttributes: no self powered */
    0xEE,   /* MaxPower 238*2 mA */

    /*---------------------------------------------------------------------------*/
    /*Data class interface descriptor*/
    0x09,   /* bLength: Endpoint Descriptor size */
    USB_DESC_TYPE_INTERFACE,  /* bDescriptorType: */
    0x00,   /* bInterfaceNumber: Number of Interface, zero based index of this interface */
    0x00,   /* bAlternateSetting: Alternate setting */
    0x02,   /* bNumEndpoints: Two endpoints used */
    0xff,   /* bInterfaceClass: vendor */
    0x00,   /* bInterfaceSubClass: */
    0x00,   /* bInterfaceProtocol: */
    0x00,   /* iInterface: */

    /*Endpoint OUT Descriptor*/
    0x07,   /* bLength: Endpoint Descriptor size */
    USB_DESC_TYPE_ENDPOINT,     /* bDescriptorType: Endpoint */
    WINUSB_OUT_EP,              /* bEndpointAddress */
    0x02,                       /* bmAttributes: Bulk */
    LOBYTE(MAX_WINUSB_PACKET_SIZE),/* wMaxPacketSize: */
    HIBYTE(MAX_WINUSB_PACKET_SIZE),
    0x00,                       /* bInterval: ignore for Bulk transfer */

    /*Endpoint IN Descriptor*/
    0x07,                       /* bLength: Endpoint Descriptor size */
    USB_DESC_TYPE_ENDPOINT,     /* bDescriptorType: Endpoint */
    WINUSB_IN_EP,               /* bEndpointAddress */
    0x02,                       /* bmAttributes: Bulk */
    LOBYTE(MAX_WINUSB_PACKET_SIZE),/* wMaxPacketSize: */
    HIBYTE(MAX_WINUSB_PACKET_SIZE),
    0x00                        /* bInterval: ignore for Bulk transfer */
} ;

#define USB_LEN_CAMPATID_DESC (0x28U)
__USB_ALIGN_BEGIN static uint8_t usb_dev_winusb_campatiddesc[USB_LEN_CAMPATID_DESC] = {
    USB_LEN_CAMPATID_DESC, 0, 0, 0, /* dwLength */
    0, 1,          /* bcdVersion 1.0 */
    4, 0,          /* wIndex: extended compat ID descriptor */
    1,             /* bCount: Number of function sections */
    0, 0, 0, 0, 0, 0, 0, /* reserve 7 bytes */
    /* function */
    0,             /* bFirstInterfaceNumber */
    1,             /* reserved */
    'W', 'I', 'N', 'U', 'S', 'B', 0, 0, /* compatibleID */
    0,   0,   0,   0,   0,   0, 0, 0,   /* subCompatibleID */
    0,   0,   0,   0,   0,   0          /* reserved 6 bytes */
};

#define USB_LEN_OS_PROPERTY_DESC (0x8EU)
__USB_ALIGN_BEGIN static uint8_t usb_dev_winusb_propertydesc[USB_LEN_OS_PROPERTY_DESC] = {
    USB_LEN_OS_PROPERTY_DESC, 0, 0, 0,    /* dwLength */
    0x00, 0x01,       /* bcdVersion 1.0 */
    0x05, 0x00,       /* wIndex: Extended Property Descriptor Index(5) */
    0x01, 0x00,       /* wCount: number of section (1) */
    /* property section */
    0x84, 0x00, 0x00, 0x00,   /* dwSize */
    0x1, 0, 0, 0,     /* dwPropertyDataType (1： A NULL-terminated Unicode String) */
    0x28, 0,          /* wPropertyNameLength (42) */
    /* bPropertyName */
    'D', 0,
    'e', 0,
    'v', 0,
    'i', 0,
    'c', 0,
    'e', 0,
    'I', 0,
    'n', 0,
    't', 0,
    'e', 0,
    'r', 0,
    'f', 0,
    'a', 0,
    'c', 0,
    'e', 0,
    'G', 0,
    'U', 0,
    'I', 0,
    'D', 0,
    0, 0,

    0x4E, 0, 0, 0,  /* dwPropertyDataLength */
    /* bPropertyData */
    '{', 0,
    '1', 0,
    '3', 0,
    'E', 0,
    'B', 0,
    '3', 0,
    '6', 0,
    '0', 0,
    'B', 0,
    '-', 0,
    'B', 0,
    'C', 0,
    '1', 0,
    'E', 0,
    '-', 0,
    '4', 0,
    '6', 0,
    'C', 0,
    'B', 0,
    '-', 0,
    'A', 0,
    'C', 0,
    '8', 0,
    'B', 0,
    '-', 0,
    'E', 0,
    'F', 0,
    '3', 0,
    'D', 0,
    'A', 0,
    '4', 0,
    '7', 0,
    'B', 0,
    '4', 0,
    '0', 0,
    '6', 0,
    '2', 0,
    '}', 0,
    0, 0,
};

/*******************************************************************************
 * Function implementation - global ('extern') and local ('static')
 ******************************************************************************/
/**
 * @brief  Initialize the WinUSB application
 * @param  [in] pdev        Device instance
 * @retval None
 */
void usb_dev_winusb_init(void *pdev)
{
    usb_opendevep(pdev, WINUSB_IN_EP, MAX_WINUSB_IN_PACKET_SIZE, EP_TYPE_BULK);
    usb_opendevep(pdev, WINUSB_OUT_EP, MAX_WINUSB_OUT_PACKET_SIZE, EP_TYPE_BULK);
    usb_readytorx(pdev, WINUSB_OUT_EP, (uint8_t *)(usb_rx_buffer), WINUSB_XFER_SIZE);
    usb_ring_head = 0U;
    usb_ring_tail = 0U;

    usb_tx_head = 0U;
    usb_tx_tail = 0U;
    usb_tx_busy = 0U;
    usb_tx_need_zlp = 0U;
    USB_Tx_State = 0U;

    if (usb_rx_sem == NULL) {
        usb_rx_sem = rt_sem_create("usb_rx", 0U, RT_IPC_FLAG_FIFO);
    }
}

/**
 * @brief  Deinitialize the WinUSB application
 * @param  [in] pdev        Device instance
 * @retval None
 */
void usb_dev_winusb_deinit(void *pdev)
{
    usb_shutdevep(pdev, WINUSB_IN_EP);
    usb_shutdevep(pdev, WINUSB_OUT_EP);
}

/**
 * @brief  Handle the setup requests
 * @param  [in] pdev        Device instance
 * @param  [in] req         usb requests
 * @retval status
 */
uint8_t usb_dev_winusb_setup(void *pdev, USB_SETUP_REQ *req)
{
    uint8_t  u8Res = USB_DEV_OK;

    switch (req->bmRequest & USB_REQ_TYPE_MASK) {
        case USB_REQ_TYPE_CLASS :
            break;
        case USB_REQ_TYPE_STANDARD:
            break;
        case USB_REQ_TYPE_VENDOR:
            usb_dev_winusb_getdesc(pdev, req);
            break;
        default:
            usb_ctrlerr(pdev);
            u8Res = USB_DEV_FAIL;
            break;
    }
    return u8Res;
}

/**
 * @brief  Data sent on non-control IN endpoint
 * @param  [in] pdev        Device instance
 * @param  [in] epnum       endpoint index
 * @retval None
 */
void usb_dev_winusb_datain(void *pdev, uint8_t epnum) {
    (void)pdev;
    (void)epnum;
    extern usb_core_instance usb_dev;

    if (usb_tx_busy == 1U) {
        // 刚发完队列里的数据帧
        usb_tx_busy = 0U;

        if (usb_tx_need_zlp == 1U) {
            // 这帧 64 对齐, 需要补 ZLP
            usb_tx_need_zlp = 0U;
            usb_tx_busy = 2U;
            usb_deveptx(&usb_dev, WINUSB_IN_EP, NULL, 0);
            return;
        }

        // 正常结束, pop 这帧
        usb_tx_tail = (uint8_t)((usb_tx_tail + 1U) % USB_TX_QUEUE_NUM);
        if (usb_tx_head != usb_tx_tail) {
            usb_dev_winusb_trigger_send();
        } else {
            USB_Tx_State = 0U;
        }
    } else if (usb_tx_busy == 2U) {
        // 刚发完 ZLP
        usb_tx_busy = 0U;
        usb_tx_tail = (uint8_t)((usb_tx_tail + 1U) % USB_TX_QUEUE_NUM);
        if (usb_tx_head != usb_tx_tail) {
            usb_dev_winusb_trigger_send();
        } else {
            USB_Tx_State = 0U;
        }
    }
}

/**
 * @brief  Data received on non-control Out endpoint
 * @param  [in] pdev        device instance
 * @param  [in] epnum       endpoint index
 * @retval None
 */
void usb_dev_winusb_dataout(void *pdev, uint8_t epnum)
{
    uint16_t cnt = (uint16_t)((usb_core_instance *)pdev)->dev.out_ep[epnum].xfer_count;
    uint16_t i = 0U;
    uint16_t next = 0U;

    // 先重挂OUT EP (先于写 ring, 否则主机下一包可能NAK)
    usb_readytorx(pdev, WINUSB_OUT_EP, (uint8_t *)(usb_rx_buffer), WINUSB_XFER_SIZE);
    if(cnt == 0U) {
        return;     // ZLP包 直接退出
    }
    // 数据入环形缓冲区
    for (i = 0U; i < cnt; ++i) {
        next = (uint16_t)((usb_ring_head + 1U) % USB_RING_SIZE);
        if (next == usb_ring_tail) {
            break;          // 缓冲数据已经满了,新来的数据直接丢弃
        }
        usb_ring[usb_ring_head] = usb_rx_buffer[i];
        usb_ring_head = next;
    }
    rt_sem_release(usb_rx_sem);     // 通知有新的数据要处理
}

/**
 * @brief  get the configuration descriptor
 * @param  [in] length          length of configuration descriptor in bytes
 * @retval the pointer to configuration descriptor buffer
 */
uint8_t *usb_dev_winusb_getcfgdesc(uint16_t *length)
{
    *length = (uint16_t)sizeof(usb_dev_winusb_cfgdesc);
    return usb_dev_winusb_cfgdesc;
}

/**
 * @brief  get the WinUSB feature descriptor
 * @param  [in] pdev        device instance
 * @param  [in] req         usb request
 * @retval None
 */
// 应用层提供的 MS OS 2.0 描述符集（实现见 usb_dev_desc.c）
extern uint8_t *usb_dev_getmsos20(uint16_t *length);

void usb_dev_winusb_getdesc(usb_core_instance *pdev, USB_SETUP_REQ *req)
{
    uint16_t len;
    uint8_t *pbuf;

    switch (req->wIndex) {
        case 0x07U:  // MS OS 2.0 descriptor set（BOS 方案）
            pbuf = usb_dev_getmsos20(&len);
            break;
        case 0x04U:  /* Extended compat ID */
            pbuf = usb_dev_winusb_campatiddesc;
            len = USB_LEN_CAMPATID_DESC;
            break;
        case 0x05U:  /* Extended properties */
            pbuf = usb_dev_winusb_propertydesc;
            len = USB_LEN_OS_PROPERTY_DESC;
            break;

        default:
            usb_ctrlerr(pdev);
            return;
    }
    if ((len != 0U) && (req->wLength != 0U))  {
        len = LL_MIN(len, req->wLength);
        usb_ctrldatatx(pdev, pbuf, len);
    }
}

int8_t usb_dev_winusb_send(const uint8_t *buf, uint16_t len) {
    if ((buf == NULL) || (len == 0U) || (len > USB_FRAME_MAX)) {
        return -1;
    }

    uint8_t next = (uint8_t)((usb_tx_head + 1U) % USB_TX_QUEUE_NUM);
    if (next == usb_tx_tail) {
        return -2;
    }
    memcpy(usb_tx_queue[usb_tx_head], buf, len);
    usb_tx_len[usb_tx_head] = len;
    usb_tx_head = next;

    if (USB_Tx_State == 0U) {
        rt_event_send(os_led_evt, OS_LED_EVT_RX);
        usb_dev_winusb_trigger_send();
    }
    return 0;
}

static void usb_dev_winusb_trigger_send(void) {
    if (usb_tx_head == usb_tx_tail) {
        USB_Tx_State = 0U;
        usb_tx_busy = 0U;
        return;
    }
    uint8_t *data = usb_tx_queue[usb_tx_tail];
    uint16_t len  = usb_tx_len[usb_tx_tail];

    // 判断发完这帧后是否要补 ZLP (64 对齐且 len > 0)
    usb_tx_need_zlp = (len > 0U && (len % MAX_WINUSB_PACKET_SIZE == 0U)) ? 1U : 0U;

    USB_Tx_State = 1U;
    usb_tx_busy  = 1U;

    extern usb_core_instance usb_dev;
    usb_deveptx(&usb_dev, WINUSB_IN_EP, data, (uint32_t)len);
}


uint8_t *usb_dev_winusb_get_ring(void) { 
    return usb_ring; 
}
uint16_t usb_dev_winusb_get_ring_size(void) { 
    return USB_RING_SIZE; 
}
volatile uint16_t *usb_dev_winusb_get_ring_head(void) { 
    return &usb_ring_head; 
}
volatile uint16_t *usb_dev_winusb_get_ring_tail(void) { 
    return &usb_ring_tail; 
}
rt_sem_t usb_dev_winusb_get_rx_sem(void) { 
    return usb_rx_sem; 
}
/*******************************************************************************
 * EOF (not truncated)
 ******************************************************************************/
