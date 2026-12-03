# usb_listen.py - 持续读 IN EP, 解析 CAN 上送帧
import usb.core
import usb.util
import struct

VID, PID = 0x2E88, 0x574A
IN_EP = 0x81
OUT_EP = 0x01
TIMEOUT = 10000  # ms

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
                
                if port == 1:  # USB_PORT_CAN
                    can = decode_can_payload(payload)
                    if can:
                        flags_str = f"{'EXT' if can['ide'] else 'STD'}{' RTR' if can['rtr'] else ''}{' FD' if can['fdf'] else ''}{' BRS' if can['brs'] else ''}"
                        print(f"[CAN RX] ID=0x{can['id']:03X} {flags_str} len={len(can['data'])} data={can['data'].hex()}")
                else:
                    print(f"[port={port} type={typ}] payload={payload.hex()}")
                    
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