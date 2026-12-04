#include "usb_box_proto.h"
#include <string.h>

uint8_t usb_proto_crc8(
    const uint8_t *data,
    uint32_t len
) {
    uint8_t crc = 0U;
    uint32_t i;
    int32_t b;

    if (data == NULL) {
        return 0U;
    }
    for (i = 0U; i < len; i++) {
        crc ^= data[i];
        for (b = 7; b >= 0; b--) {
            crc = (crc & 0x80U)
                ? (uint8_t)((crc << 1) ^ 0x07U)
                : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

uint16_t usb_proto_build(
    uint8_t port_mask,
    uint8_t type,
    const uint8_t *payload,
    uint16_t payload_len,
    uint8_t *out_frame
) {
    uint16_t body_len = USB_PROTO_OFFSET_HDR + payload_len;

    out_frame[USB_PROTO_OFFSET_MAGIC] = USB_PROTO_MAGIC;
    out_frame[USB_PROTO_OFFSET_PORT] = port_mask;
    out_frame[USB_PROTO_OFFSET_TYPE] = type;
    out_frame[USB_PROTO_OFFSET_LEN]  = (uint8_t)(payload_len & 0xFFU);
    out_frame[USB_PROTO_OFFSET_LEN + 1] = (uint8_t)((payload_len >> 8U) & 0xFFU);

    if ((payload_len > 0U) && (payload != NULL)) {
        (void)memcpy(out_frame + USB_PROTO_OFFSET_HDR, payload, payload_len);
    }
    out_frame[body_len] = usb_proto_crc8(out_frame, body_len);
    return (uint16_t)(body_len + 1U);
}

int32_t usb_proto_parse(
    const uint8_t *ring, 
    uint16_t avail, 
    uint8_t *out_frame
) {
    uint16_t i = 0U;
    uint16_t payload_len = 0U;
    uint16_t frame_total = 0U;
    uint16_t remain;
    uint8_t calc_crc;
    
    // 参数校验
    if ((ring ==NULL) || (out_frame == NULL) || (avail == 0U)) {
        return 0 ;
    }
    
    // 解析帧头
    for (i = 0U; i < avail; ++i) {
        if (ring[i] != USB_PROTO_MAGIC) {
            continue;
        }
        // 找到了帧头, 继续
        // 检查头够不够
        remain = (uint16_t)(avail - i);
        if (remain <= USB_PROTO_OFFSET_HDR) {   // 不够
            return 0;
        }

        // 读payload_len 
        payload_len = (uint16_t)(ring[i + USB_PROTO_OFFSET_LEN]
                    | ((uint16_t)ring[i + USB_PROTO_OFFSET_LEN + 1] << 8U)
        );

        // 校验payload_len 长度是否合法
        if (payload_len > USB_PROTO_PAYLOAD_MAX) {
            continue;
        }

        // 算帧总长 5 + payload_len + 1(crc)
        frame_total = (uint16_t)(USB_PROTO_OFFSET_HDR + payload_len + 1U);
        // 校验帧总长
        if (frame_total > USB_PROTO_FRAME_MAX) {
            continue;
        }
        // 先在 ring 里算 CRC，CRC 错了直接跳过，省一次 memcpy
        calc_crc = usb_proto_crc8(ring + i, (uint32_t)(frame_total - 1U));
        if (calc_crc != ring[i + frame_total - 1U]) {
            continue;   // CRC 错，丢掉
        }
        // 拷贝到out_frame
        (void)memcpy(out_frame, ring + i, frame_total);
        return (int32_t)frame_total;
    }
    return 0;
}
