# usb_listen.py - 持续读 IN EP, 解析 CAN 上送帧
import usb.core
import usb.util
import struct

VID, PID = 0x2E88, 0x574A
IN_EP = 0x81
OUT_EP = 0x01
TIMEOUT = 10000  # ms

# ========== PORT 位图 (对应 usb_box_proto.h) ==========
PORT_NAMES = [
    (0x01, "USB"),
    (0x02, "CAN"),
    (0x04, "RS232_1"),
    (0x08, "RS232_2"),
    (0x10, "RS485"),
    (0x20, "LIN"),
    (0x40, "SPI"),
    (0x80, "I2C"),
]

# ========== type 名称 (按来源端口区分) ==========
TYPE_NAMES = {
    "CAN": {
        0x00: "GET_CFG",
        0x10: "SET_CFG",
        0x11: "SET_ENCRYPT",
        0x20: "TX_IV",
        0x21: "RX_EVENT",
        0x22: "TX_DATA",
        0x23: "RX_DATA",
    },
    "USB": {
        0x00: "GET_INFO",
        0x10: "SET_DESC_CFG",
        0x11: "RESET",
        0x12: "CREATE_IV",
        0x13: "SET_AES_KEY",
        0x20: "FLASH_READ",
        0x21: "FLASH_WRITE",
    },
}

def port_str(port):
    """port 位图 -> 可读名称, 如 0x02 -> 'CAN', 0x03 -> 'USB|CAN'"""
    names = [name for mask, name in PORT_NAMES if port & mask]
    return "|".join(names) if names else f"UNKNOWN(0x{port:02X})"

def type_str(port, typ):
    """根据来源端口查 type 名称"""
    for mask, name in PORT_NAMES:
        if port & mask and name in TYPE_NAMES:
            return TYPE_NAMES[name].get(typ, f"0x{typ:02X}")
    return f"0x{typ:02X}"

def crc8_smbus(data):
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            if crc & 0x80:
                crc = (crc << 1) ^ 0x07
            else:
                crc <<= 1
            crc &= 0xFF
    return crc

def parse_frame(raw):
    if len(raw) < 6:
        return None
    magic, port, typ = raw[0], raw[1], raw[2]
    if magic != 0xAA:
        return None
    plen = raw[3] | (raw[4] << 8)
    frame_total = 5 + plen + 1
    if len(raw) < frame_total:
        return None
    if crc8_smbus(raw[:frame_total-1]) != raw[frame_total-1]:
        return None
    payload = raw[5:5+plen]
    return port, typ, payload

def decode_can_payload(p):
    if len(p) < 6:
        return None
    can_id = p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24)
    flags = p[4]
    data_len = p[5]
    data = p[6:6+data_len]
    ide = flags & 1
    rtr = (flags >> 1) & 1
    fdf = (flags >> 2) & 1
    brs = (flags >> 3) & 1
    return {
        'id': can_id,
        'ide': ide,
        'rtr': rtr,
        'fdf': fdf,
        'brs': brs,
        'data': bytes(data),
    }

dev = usb.core.find(idVendor=VID, idProduct=PID)
if dev is None:
    print("设备没找到"); exit()

# claim 接口
cfg = dev.get_active_configuration()
intf = cfg[(0,0)]
usb.util.claim_interface(dev, intf)

print(f"Listening on IN EP {hex(IN_EP)}... Ctrl+C to stop")
print("另一台 CAN 设备发帧过来, 这里应该能收到\n")

# 循环读 IN
buf = bytearray(262)  # 一帧最大 262
frame_buf = bytearray()  # 累积缓冲

try:
    while True:
        try:
            data = dev.read(IN_EP, 64, TIMEOUT)  # 每次最多 MPS=64
            if len(data) == 0:
                continue
            frame_buf.extend(data)
            
            # 尝试从中解析完整帧
            while True:
                idx = frame_buf.find(0xAA)
                if idx < 0:
                    frame_buf.clear()
                    break
                if idx > 0:
                    del frame_buf[:idx]  # 丢掉 magic 前的垃圾
                
                if len(frame_buf) < 6:  # 至少 magic+port+type+len(2)+crc 头
                    break
                
                plen = frame_buf[3] | (frame_buf[4] << 8)
                total = 5 + plen + 1
                if len(frame_buf) < total:
                    break  # 还没收完整
                
                raw = bytes(frame_buf[:total])
                del frame_buf[:total]
                
                result = parse_frame(raw)
                if result is None:
                    print(f"[CRC/格式错误] raw={raw.hex()}")
                    continue
                port, typ, payload = result
                pname = port_str(port)
                tname = type_str(port, typ)

                # CAN 数据帧上报: port 含 CAN bit, type=RX_DATA(0x23)
                if (port & 0x02) and typ == 0x23:
                    can = decode_can_payload(payload)
                    if can:
                        flags_str = f"{'EXT' if can['ide'] else 'STD'}{' RTR' if can['rtr'] else ''}{' FD' if can['fdf'] else ''}{' BRS' if can['brs'] else ''}"
                        print(f"[{pname}] {tname}: ID=0x{can['id']:03X} {flags_str} len={len(can['data'])} data={can['data'].hex()}")
                    else:
                        print(f"[{pname}] {tname}: payload 太短 {payload.hex()}")
                # CAN 错误事件: type=RX_EVENT(0x21), payload=[err, cnt_lo, cnt_hi]
                elif (port & 0x02) and typ == 0x21 and len(payload) >= 3:
                    err, cnt = payload[0], payload[1] | (payload[2] << 8)
                    print(f"[{pname}] {tname}: err=0x{err:02X} count={cnt}")
                else:
                    print(f"[{pname}] {tname} (port=0x{port:02X} type=0x{typ:02X}) "
                          f"len={len(payload)} payload={payload.hex()}")
                    
        except usb.core.USBError as e:
            if e.errno == 110:  # timeout
                continue
            print(f"USB error: {e}")
            break
except KeyboardInterrupt:
    pass
finally:
    usb.util.release_interface(dev, intf)
    print("\nDone.")