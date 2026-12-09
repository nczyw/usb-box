#!/usr/bin/env python3
"""
CAN 命令测试脚本 —— 覆盖 handle_can() 的全部分支 (L115-221)
不触发 EEPROM 写入: 跳过 SET_CFG, 只测试 GET_CFG / SET_ENCRYPT / TX_IV / TX_DATA
"""
import usb.core
import usb.util
import struct
import time
import sys

# ========== 设备 ==========
VID, PID = 0x2E88, 0x574A
OUT_EP = 0x01
IN_EP  = 0x81
TIMEOUT = 1000

# ========== 协议常量 (usb_box_proto.h) ==========
# PORT 位图 (每个 bit 对应一个转发端口)
PROTO_PORT_USB_MASK = 0x01     # bit0: 转发给 USB
PROTO_PORT_CAN_MASK = 0x02     # bit1: 转发给 CAN

# CAN 专属命令 (type 0x10~0x1F, 严格单 port)
CAN_TYPE_GET_CFG     = 0x10
CAN_TYPE_SET_CFG     = 0x11
CAN_TYPE_SET_ENCRYPT = 0x12
CAN_TYPE_TX_IV       = 0x13
CAN_TYPE_SET_REINIT  = 0x1F

# CAN 主动事件 (type 0xE0~0xEF, 设备→HOST 单向上报)
CAN_TYPE_RX_EVENT    = 0xE0

# 透传数据 (type 0xF0~0xFF, 允许多 port)
TYPE_TX_DATA         = 0xF0   # HOST→设备→物理端口 (旧名 TYPE_TX_DATA)
TYPE_RX_DATA         = 0xF1   # 物理端口→设备→HOST 主动上报 (旧名 CAN_TYPE_RX_DATA)

# USB 专属命令 (can_test 里用到 CREATE_IV / REBOOT)
USB_TYPE_CREATE_IV   = 0x03
USB_TYPE_REBOOT      = 0x0F

MULTI_PORT_ADDR_BASE = 0xF0   # >= 此值的 type 允许多 port

USB_ERR_OK           = 0x00
USB_ERR_UNKNOWN_TYPE = 0x01
USB_ERR_LENGTH       = 0x02
USB_ERR_PARAM        = 0x03
USB_ERR_NO_IV        = 0x04
USB_ERR_CAN_BUS      = 0x05
USB_ERR_HW           = 0x06

ERR_STR = {
    0x00: "OK",
    0x01: "UNKNOWN_TYPE",
    0x02: "LENGTH",
    0x03: "PARAM",
    0x04: "NO_IV",
    0x05: "CAN_BUS",
    0x06: "HW",
}

# ========== can_cfg_t 布局 (hardware/inc/can.h) ==========
# 全部 __attribute__((packed))
# Header (4B):  magic(u16) + version(u8) + reserved(u8)
# filter[16] (192B):  { u32 id, u32 mask, u8 id_type, u8 rfu[3] } × 16
# classic (16B):  { u32 prescaler, u32 time_seg1, u32 time_seg2, u32 sjw }
# fd (20B):  fast(4×u32=16) + fd_enable(u8) + fd_mode(u8) + tdc_enable(u8) + rfu(u8)
# scalars (7B):  can_clk_src(u8) + filter_count(u8) + work_mode(u8)
#                + can_encrypt_enable(u8) + port_mask(u8) + crc(u16)
CAN_CFG_SIZE = 239   # +1B port_mask 字段
CAN_EEPROM_MAGIC    = 0x4341   # 'C''A'
CAN_EEPROM_VERSION  = 0x01
CLK_CANCLK_SYSCLK_DIV2 = 0x01
CAN_WORK_MD_NORMAL  = 0
CAN_FILTER_MAX      = 16

# AES IV (TX_IV 发送 10B, 这里用固定值让脚本可重复)
AES_IV_SIZE         = 16        # aes.h
CAN_BROADCAST_IV_ID = 0x7FF     # can.h


# ========== USB 协议工具 ==========
def crc8(data):
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xFF if (crc & 0x80) else (crc << 1) & 0xFF
    return crc

def build_frame(port, typ, payload=b''):
    body = bytes([0xAA, port, typ]) + struct.pack('<H', len(payload)) + payload
    return body + bytes([crc8(body)])

def parse_frame(raw):
    raw = bytes(raw)
    if len(raw) < 6 or raw[0] != 0xAA:
        return None
    plen = raw[3] | (raw[4] << 8)
    total = 5 + plen + 1
    if len(raw) < total:
        return None
    if crc8(raw[:total-1]) != raw[total-1]:
        return None
    return raw[1], raw[2], raw[5:5+plen]


# ========== can_cfg_t 打包 / 解析 ==========
# HC32F472 硬件 CRC16 = CRC-16/X25 (poly=0x1021, init=0xFFFF, 反射, 最终 XOR 0xFFFF)
def crc16_ccitt(data):
    def reflect8(b):
        r = 0
        for i in range(8):
            if b & (1 << i): r |= (1 << (7 - i))
        return r

    def reflect16(v):
        r = 0
        for i in range(16):
            if v & (1 << i): r |= (1 << (15 - i))
        return r

    crc = 0xFFFF
    for b in data:
        crc ^= (reflect8(b) << 8)
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if (crc & 0x8000) else (crc << 1) & 0xFFFF
    return reflect16(crc) ^ 0xFFFF

def make_default_can_cfg():
    """返回一份 can_cfg_t 原始字节, 满足 can_cfg_check().
    默认值对应 hardware/src/can.c can_cfg_default()."""
    buf = bytearray(CAN_CFG_SIZE)
    off = 0
    # header
    struct.pack_into('<HBB', buf, off, CAN_EEPROM_MAGIC, CAN_EEPROM_VERSION, 0)
    off += 4
    # filter[16] = 192B; 只设置 filter[0] 为全匹配, 其余置零
    struct.pack_into('<IIIBBB', buf, off, 0, 0x1FFFFFFF, 2, 0, 0, 0)
    off += 192
    # classic 1Mbps
    struct.pack_into('<IIII', buf, off, 2, 24, 6, 4)
    off += 16
    # fd
    struct.pack_into('<IIII', buf, off, 1, 9, 3, 3)   # fd.fast 5Mbps
    off += 16
    buf[off:off+4] = bytes([1, 1, 1, 0])               # fd_enable=1 fd_mode=1 tdc_enable=1 rfu=0
    off += 4
    # scalars
    buf[off:off+5] = bytes([
        CLK_CANCLK_SYSCLK_DIV2,   # can_clk_src
        1,                         # filter_count
        CAN_WORK_MD_NORMAL,        # work_mode
        0,                         # can_encrypt_enable
        PROTO_PORT_USB_MASK,       # port_mask 默认只转发给 USB
    ])
    off += 5
    # crc 留空 → 让 set_all 内部重算
    struct.pack_into('<H', buf, off, 0)
    return bytes(buf)

def parse_can_cfg(raw):
    """解析 CAN_TYPE_GET_CFG 的 payload"""
    raw = bytes(raw)
    if len(raw) < CAN_CFG_SIZE:
        return None
    off = 0
    magic, version, reserved = struct.unpack_from('<HBB', raw, off); off += 4
    filters = []
    for i in range(CAN_FILTER_MAX):
        fid, fmask, ftype, _, _, _ = struct.unpack_from('<IIIBBB', raw, off)
        filters.append({'id': fid, 'mask': fmask, 'id_type': ftype})
        off += 12
    classic = struct.unpack_from('<IIII', raw, off); off += 16
    fd_fast = struct.unpack_from('<IIII', raw, off); off += 16
    fd_enable, fd_mode, tdc_enable = raw[off:off+3]; off += 4
    can_clk_src, filter_count, work_mode, can_encrypt_enable, port_mask = raw[off:off+5]; off += 5
    crc_stored = struct.unpack_from('<H', raw, off)[0]
    crc_calc = crc16_ccitt(raw[:CAN_CFG_SIZE - 2])
    return {
        'magic': magic, 'version': version,
        'filter_count': filter_count, 'work_mode': work_mode,
        'can_clk_src': can_clk_src, 'can_encrypt_enable': can_encrypt_enable,
        'port_mask': port_mask,
        'classic': classic, 'fd_fast': fd_fast,
        'fd_enable': fd_enable, 'fd_mode': fd_mode, 'tdc_enable': tdc_enable,
        'crc_stored': crc_stored, 'crc_calc': crc_calc,
        'crc_ok': crc_stored == crc_calc,
    }


# ========== TYPE_TX_DATA 辅助 ==========
def build_tx_data(can_id, data, ext=False, rtr=False, fdf=False, brs=False):
    """payload 格式: ID(4B LE) + flags(1B) + data_len(1B) + data(NB)
    对应 task_usb.c L195-203 的解析"""
    flags  = (0x01 if ext else 0x00) \
           | (0x02 if rtr else 0x00) \
           | (0x04 if fdf else 0x00) \
           | (0x08 if brs else 0x00)
    return struct.pack('<I', can_id) + bytes([flags, len(data)]) + bytes(data)


# ========== USB 操作 ==========
def open_dev():
    dev = usb.core.find(idVendor=VID, idProduct=PID)
    if dev is None:
        return None
    usb.util.claim_interface(dev, 0)
    return dev

def close_dev(dev):
    if dev:
        try:
            usb.util.release_interface(dev, 0)
            usb.util.dispose_resources(dev)
        except Exception:
            pass

def _drain_in(dev):
    """非阻塞式 drain IN EP 残留. WinUSB bulk IN 拆包 (如 244B=4*64+52)
    可能让 dev.read(512) 只拿到部分数据, 剩余挂在 FIFO 里,
    下一次 dev.read() 先吐旧帧 → 错位! 所以每次 canx/探测前必须先 drain."""
    for _ in range(5):
        try:
            _ = bytes(dev.read(IN_EP, 512, 50))   # 50ms timeout = 几乎非阻塞
        except usb.core.USBError:
            break

def canx(dev, typ, payload=b'', timeout=TIMEOUT, verbose=True):
    """发一帧 CAN port 命令, 并尝试读回包.
    返回 (port, type, payload) 或 None 表示无回包/超时/解析失败.
    任何 USBError 都不会抛出, 统一返回 None."""
    # 1) 先 drain IN EP 残留 —— 避免上一个回包没被读干净导致错位
    _drain_in(dev)

    # 2) 发 OUT
    tx = build_frame(PROTO_PORT_CAN_MASK, typ, payload)
    try:
        dev.write(OUT_EP, tx, timeout)
    except usb.core.USBError as e:
        if verbose:
            print(f"  [USB OUT 写入失败] {e}")
        return None

    # 3) 等固件处理 + 读 IN (一次性读 512B, pyusb 会循环拼齐所有可用 packet)
    time.sleep(0.05)
    try:
        raw = bytes(dev.read(IN_EP, 512, timeout))
    except usb.core.USBError as e:
        if verbose:
            print(f"  [USB timeout / IN EP 空] ({e})")
        return None
    if len(raw) == 0:
        if verbose:
            print(f"  [USB IN EP 返回空数组]")
        return None

    resp = parse_frame(raw)
    if resp is None and verbose:
        print(f"  [IN EP 有数据但 parse_frame 失败] raw[{len(raw)}]={raw.hex()}")
    return resp

def canx_retry(dev, typ, payload=b'', retries=3, timeout=TIMEOUT,
               retry_wait=0.5, verbose=True):
    """canx 的带重试版本 —— SET_CFG 这种会触发 EEPROM 读写 + CAN reinit,
    可能需要多次等待 + drain IN EP 残留才能拿到回包."""
    for attempt in range(1, retries + 1):
        if verbose:
            print(f"  → 尝试 {attempt}/{retries} (timeout={timeout}ms)...")
        # 先 drain IN EP 残留 + sleep, 让设备有时间消化 USB 协议栈
        time.sleep(retry_wait)
        try:
            _ = bytes(dev.read(IN_EP, 512, 100))   # 非阻塞式 drain, 100ms timeout
        except Exception:
            pass
        resp = canx(dev, typ, payload, timeout=timeout, verbose=verbose)
        if resp is not None:
            return resp
        if verbose and attempt < retries:
            print(f"  ↳ 失败, sleep {retry_wait}s 后重试")
    return resp

def can_fire(dev, typ, payload=b'', timeout=TIMEOUT):
    """发一帧 CAN port 命令, 只 write 不 read (fire-and-forget).
    用于 TX_DATA / TX_IV 成功路径 —— 固件 (void)can_tx(), 不回 USB ACK.
    返回 True 表示 USB OUT 写入成功, False 表示写失败."""
    tx = build_frame(PROTO_PORT_CAN_MASK, typ, payload)
    try:
        dev.write(OUT_EP, tx, timeout)
        return True
    except usb.core.USBError as e:
        print(f"  [USB OUT 写入失败] {e}")
        return False

def ack_byte(resp):
    if resp is None:
        return None
    p, t, pl = resp
    return pl[0] if pl else None

def show_resp(resp):
    if resp is None:
        return "NO-RESP"
    p, t, pl = resp
    return f"port=0x{p:02X} type=0x{t:02X} payload[{len(pl)}]={pl.hex()}"

def port_mask_str(mask):
    """把 port_mask 位图翻译成可读字符串, 例如 0x03 → "USB|CAN" """
    NAMES = [
        (PROTO_PORT_USB_MASK,    "USB"),
        (PROTO_PORT_CAN_MASK,    "CAN"),
        (0x04, "RS232_1"),   # 将来实现
        (0x08, "RS232_2"),
        (0x10, "RS485"),
        (0x20, "LIN"),
        (0x40, "SPI"),
        (0x80, "I2C"),
    ]
    parts = [name for m, name in NAMES if mask & m]
    return "|".join(parts) if parts else "(none)"


# ========== 测试入口 ==========
def main():
    dev = open_dev()
    if dev is None:
        print(f"❌ 找不到设备 VID=0x{VID:04X} PID=0x{PID:04X}")
        sys.exit(1)
    print("✅ 设备已连接")

    results = []

    # ---- 1. CAN_TYPE_GET_CFG (type=0x00) ----
    print("\n" + "=" * 60)
    print("测试 1: GET_CFG  ——  读取当前 CAN 配置 (EEPROM→RAM)")
    print("=" * 60)
    resp = canx(dev, CAN_TYPE_GET_CFG, b'')
    if resp is not None and len(resp[2]) == CAN_CFG_SIZE:
        cfg = parse_can_cfg(resp[2])
        if cfg:
            print(f"  magic  = 0x{cfg['magic']:04X}  version={cfg['version']}")
            print(f"  filter_count = {cfg['filter_count']}  work_mode={cfg['work_mode']}")
            print(f"  can_clk_src  = 0x{cfg['can_clk_src']:02X}")
            print(f"  encrypt_en   = {cfg['can_encrypt_enable']}")
            print(f"  port_mask    = 0x{cfg['port_mask']:02X} ({port_mask_str(cfg['port_mask'])})")
            print(f"  classic 1M  : prescaler={cfg['classic'][0]} seg1={cfg['classic'][1]} seg2={cfg['classic'][2]} sjw={cfg['classic'][3]}")
            print(f"  fd 5M       : prescaler={cfg['fd_fast'][0]} seg1={cfg['fd_fast'][1]} seg2={cfg['fd_fast'][2]} sjw={cfg['fd_fast'][3]}")
            print(f"  fd_enable={cfg['fd_enable']} fd_mode={cfg['fd_mode']} tdc_enable={cfg['tdc_enable']}")
            print(f"  CRC16 stored=0x{cfg['crc_stored']:04X} calc=0x{cfg['crc_calc']:04X}  {'✅' if cfg['crc_ok'] else '❌'}")
            print(f"  → payload {len(resp[2])}B (期望 {CAN_CFG_SIZE}B) {'✅' if len(resp[2]) == CAN_CFG_SIZE else '⚠️'}")
            results.append(("GET_CFG OK", True))
        else:
            print(f"  ❌ 解析失败, raw={show_resp(resp)}")
            results.append(("GET_CFG parse fail", False))
    else:
        print(f"  ❌ 失败: {show_resp(resp)}")
        results.append(("GET_CFG", False))

    # ---- 2. GET_CFG 带错误长度 (应该返回 USB_ERR_LENGTH) ----
    print("\n" + "=" * 60)
    print("测试 2: GET_CFG 非法 payload (plen≠0) —— 应返回 ERR_LENGTH")
    print("=" * 60)
    resp = canx(dev, CAN_TYPE_GET_CFG, b'\x01')   # 塞 1B 垃圾
    ack = ack_byte(resp)
    print(f"  {show_resp(resp)}")
    ok = (ack == USB_ERR_LENGTH)
    results.append(("GET_CFG bad plen", ok))
    print(f"  → {'✅ ERR_LENGTH 正确' if ok else f'❌ 期望 ERR_LENGTH 实际 {ack}'}")

    # ---- 3. SET_ENCRYPT (type=0x11) —— 只改 RAM, 即使 EEPROM 写坏也能工作 ----
    print("\n" + "=" * 60)
    print("测试 3: SET_ENCRYPT=1 (使能加密)")
    print("=" * 60)
    resp = canx(dev, CAN_TYPE_SET_ENCRYPT, b'\x01')
    ack = ack_byte(resp)
    print(f"  {show_resp(resp)}")
    ok = (ack == USB_ERR_OK)
    results.append(("SET_ENCRYPT=1", ok))
    print(f"  → {'✅ OK' if ok else f'❌ 期望 OK 实际 {ack}'}")

    # 再读一次 GET_CFG 验证 RAM 确实改了
    resp2 = canx(dev, CAN_TYPE_GET_CFG, b'')
    if resp2 and len(resp2[2]) >= CAN_CFG_SIZE:
        cfg2 = parse_can_cfg(resp2[2])
        ok2 = (cfg2['can_encrypt_enable'] == 1) if cfg2 else False
        print(f"  回读 encrypt_enable={cfg2['can_encrypt_enable'] if cfg2 else '?'}  {'✅' if ok2 else '❌'}")
        results.append(("SET_ENCRYPT 生效", ok2))

    print("\n" + "=" * 60)
    print("测试 4: SET_ENCRYPT=0 (关闭加密, 恢复默认)")
    print("=" * 60)
    resp = canx(dev, CAN_TYPE_SET_ENCRYPT, b'\x00')
    ack = ack_byte(resp)
    print(f"  {show_resp(resp)}")
    ok = (ack == USB_ERR_OK)
    results.append(("SET_ENCRYPT=0", ok))
    print(f"  → {'✅ OK' if ok else f'❌ 期望 OK 实际 {ack}'}")

    # ---- 5. SET_ENCRYPT 错误长度 ----
    print("\n" + "=" * 60)
    print("测试 5: SET_ENCRYPT 非法 payload —— 应返回 ERR_LENGTH")
    print("=" * 60)
    resp = canx(dev, CAN_TYPE_SET_ENCRYPT, b'')       # plen=0
    ack = ack_byte(resp)
    print(f"  plen=0 : {show_resp(resp)}  {'✅ ERR_LENGTH' if ack == USB_ERR_LENGTH else f'❌ got {ack}'}")
    results.append(("SET_ENCRYPT plen=0", ack == USB_ERR_LENGTH))

    resp = canx(dev, CAN_TYPE_SET_ENCRYPT, b'\x01\x02')  # plen=2
    ack = ack_byte(resp)
    print(f"  plen=2 : {show_resp(resp)}  {'✅ ERR_LENGTH' if ack == USB_ERR_LENGTH else f'❌ got {ack}'}")
    results.append(("SET_ENCRYPT plen=2", ack == USB_ERR_LENGTH))

    # ---- 5.5 SET_REINIT (软件重初始化 CAN) ----
    print("\n" + "=" * 60)
    print("测试 5.5: SET_REINIT —— 软件重初始化 CAN 控制器")
    print("  策略: 发 SET_REINIT → sleep 让固件完成 reinit → GET_CFG 验证还能正常回")
    print("=" * 60)
    resp = canx(dev, CAN_TYPE_SET_REINIT, b'')
    ack = ack_byte(resp)
    print(f"  正常请求 : {show_resp(resp)}  {'✅ OK' if ack == USB_ERR_OK else f'❌ got {ack}'}")
    ok_reinit = (ack == USB_ERR_OK)
    results.append(("SET_REINIT OK", ok_reinit))

    # reinit 需要一点时间, sleep 让固件跑完
    time.sleep(0.5)

    # 再发一次 GET_CFG, 确认 reinit 之后 CAN 通信正常
    # 注意: GET_CFG 不回 ACK 错误码, payload 直接是完整 can_cfg_t 结构体
    resp2 = canx(dev, CAN_TYPE_GET_CFG, b'')
    plen2 = len(resp2[2]) if resp2 else 0
    cfg2 = parse_can_cfg(resp2[2]) if (resp2 and plen2 == CAN_CFG_SIZE) else None
    ok_get = (cfg2 is not None and cfg2["magic"] == CAN_EEPROM_MAGIC and cfg2["crc_ok"])
    if ok_get:
        print(f"  reinit 后 GET_CFG: {show_resp(resp2)}  ✅ 通了 (magic=0x{cfg2['magic']:04X} crc_ok)")
    else:
        print(f"  reinit 后 GET_CFG: {show_resp(resp2)}  ❌ plen={plen2}")
    results.append(("SET_REINIT 后通信正常", ok_get))

    # plen≠0 应返回 ERR_LENGTH
    resp3 = canx(dev, CAN_TYPE_SET_REINIT, b'\x01')
    ack3 = ack_byte(resp3)
    ok_len = (ack3 == USB_ERR_LENGTH)
    print(f"  plen≠0 : {show_resp(resp3)}  {'✅ ERR_LENGTH' if ok_len else f'❌ got {ack3}'}")
    results.append(("SET_REINIT plen≠0", ok_len))

    # ---- 6. TX_DATA 经典 CAN 标准帧 (fire-and-forget, 固件不回 USB ACK) ----
    print("\n" + "=" * 60)
    print("测试 6: TX_DATA 经典 CAN 标准帧 ID=0x123 8B  [fire-and-forget]")
    print("=" * 60)
    payload = build_tx_data(0x123, bytes([1,2,3,4,5,6,7,8]), fdf=False)
    ok = can_fire(dev, TYPE_TX_DATA, payload)
    results.append(("TX_DATA classic", ok))
    print(f"  → {'✅ USB OUT 写入成功 (CAN 总线回码请抓分析仪)' if ok else '❌ USB OUT 写入失败'}")

    # ---- 7. TX_DATA CAN-FD 扩展帧 64B ----
    print("\n" + "=" * 60)
    print("测试 7: TX_DATA CAN-FD 扩展帧 ID=0x1ABCDEF 64B  [fire-and-forget]")
    print("=" * 60)
    payload = build_tx_data(0x1ABCDEF, bytes(range(64)), ext=True, fdf=True)
    ok = can_fire(dev, TYPE_TX_DATA, payload)
    results.append(("TX_DATA FD ext 64B", ok))
    print(f"  → {'✅ USB OUT 写入成功' if ok else '❌ USB OUT 写入失败'}")

    # ---- 8. TX_DATA FD 非法长度 (9B -> 应被 can_size_to_dlc 返回 -1) ----
    print("\n" + "=" * 60)
    print("测试 8: TX_DATA CAN-FD 9B (非法 DLC, 应返回 ERR_PARAM)")
    print("=" * 60)
    payload = build_tx_data(0x900, bytes([1]*9), fdf=True)
    resp = canx(dev, TYPE_TX_DATA, payload)
    ack = ack_byte(resp)
    print(f"  {show_resp(resp)}")
    ok = (ack == USB_ERR_PARAM)
    results.append(("TX_DATA FD bad len", ok))
    print(f"  → {'✅ ERR_PARAM 正确' if ok else f'❌ 期望 ERR_PARAM 实际 {ack}'}")

    # ---- 9. TX_DATA 经典 CAN data_len=9 (>8 也应 ERR_PARAM) ----
    print("\n" + "=" * 60)
    print("测试 9: TX_DATA 经典 CAN 9B (超 8B 上限, 应 ERR_PARAM)")
    print("=" * 60)
    payload = build_tx_data(0x901, bytes([1]*9), fdf=False)
    resp = canx(dev, TYPE_TX_DATA, payload)
    ack = ack_byte(resp)
    print(f"  {show_resp(resp)}")
    ok = (ack == USB_ERR_PARAM)
    results.append(("TX_DATA classic >8B", ok))
    print(f"  → {'✅ ERR_PARAM 正确' if ok else f'❌ 期望 ERR_PARAM 实际 {ack}'}")

    # ---- 10. TX_DATA 不完整 payload (plen<6) ----
    print("\n" + "=" * 60)
    print("测试 10: TX_DATA plen=3 (<6, 应 ERR_LENGTH)")
    print("=" * 60)
    resp = canx(dev, TYPE_TX_DATA, b'\x00\x01\x02')
    ack = ack_byte(resp)
    print(f"  {show_resp(resp)}")
    ok = (ack == USB_ERR_LENGTH)
    results.append(("TX_DATA plen<6", ok))
    print(f"  → {'✅ ERR_LENGTH 正确' if ok else f'❌ 期望 ERR_LENGTH 实际 {ack}'}")

    # ---- 11. TX_DATA data_len 与 plen 不一致 ----
    print("\n" + "=" * 60)
    print("测试 11: TX_DATA plen 与 data_len 不匹配 (应 ERR_LENGTH)")
    print("=" * 60)
    # ID=0x123 + flags=0 + data_len=5, 但实际只塞了 3 字节 data
    payload = build_tx_data(0x123, bytes([1,2,3]))[:5]   # 截断成 len(data_len)=5 但 plen=8
    # 更直接地手动构造: plen=9, 但 data_len 字段=5
    payload = struct.pack('<I', 0x123) + bytes([0, 5]) + bytes([1,2,3])
    resp = canx(dev, TYPE_TX_DATA, payload)
    ack = ack_byte(resp)
    print(f"  plen={len(payload)}, data_len字段=5, 实际data=3B")
    print(f"  {show_resp(resp)}")
    ok = (ack == USB_ERR_LENGTH)
    results.append(("TX_DATA plen mismatch", ok))
    print(f"  → {'✅ ERR_LENGTH 正确' if ok else f'❌ 期望 ERR_LENGTH 实际 {ack}'}")

    # ---- 12. 未知 type ----
    print("\n" + "=" * 60)
    print("测试 12: 未知 type=0x99 —— 应返回 ERR_UNKNOWN_TYPE")
    print("=" * 60)
    resp = canx(dev, 0x99, b'')
    ack = ack_byte(resp)
    print(f"  {show_resp(resp)}")
    ok = (ack == USB_ERR_UNKNOWN_TYPE)
    results.append(("UNKNOWN_TYPE", ok))
    print(f"  → {'✅ ERR_UNKNOWN_TYPE 正确' if ok else f'❌ 期望 UNKNOWN_TYPE 实际 {ack}'}")

    # ---- 13. TX_IV (需要先由 USB_TYPE_CREATE_IV 生成, 两者都已改成 fire-and-forget) ----
    print("\n" + "=" * 60)
    print("测试 13: USB CREATE_IV + CAN TX_IV  [fire-and-forget]")
    print("=" * 60)
    # 先确认 USB port 的 CREATE_IV 还正常回 ACK
    tx_create = build_frame(PROTO_PORT_USB_MASK, USB_TYPE_CREATE_IV, b'')   # port=bit0, USB_TYPE_CREATE_IV
    try:
        dev.write(OUT_EP, tx_create, TIMEOUT)
        time.sleep(0.05)
        raw = bytes(dev.read(IN_EP, 512, TIMEOUT))
        resp_create = parse_frame(raw)
    except usb.core.USBError as e:
        print(f"  USB CREATE_IV: USB 出错 {e}")
        resp_create = None
    ack_create = ack_byte(resp_create) if resp_create else None
    print(f"  USB CREATE_IV (port=0): {show_resp(resp_create)}  {'✅ OK' if ack_create == USB_ERR_OK else f'❌ ack={ack_create}'}")

    # CAN port 的 TX_IV: (void)can_tx(), 不回 USB ACK
    ok = can_fire(dev, CAN_TYPE_TX_IV, b'')
    results.append(("TX_IV", ok))
    print(f"  CAN TX_IV (port=1)    : → {'✅ USB OUT 写入成功 (IV 广播到 CAN ID=0x7FF)' if ok else '❌ USB OUT 写入失败'}")

    # ---- 14. CAN_TYPE_SET_CFG —— 按 can_cfg_default() 写完整配置到 EEPROM ----
    print("\n" + "=" * 60)
    print("测试 14: SET_CFG —— 写完整 can_cfg_t (239B) 到 EEPROM")
    print("  数据来源: hardware/src/can.c can_cfg_default()")
    print("  策略: fire-and-forget 发 SET_CFG → sleep 让固件跑 EEPROM + reinit → GET_CFG 回读验证")
    print("=" * 60)
    default_cfg = make_default_can_cfg()

    # 从 default_cfg 里解析关键字段做打印 (offset 和 C 结构体对齐)
    SCALAR_OFF = 4 + 192 + 16 + 20   # header(4)+filter[16](192)+classic(16)+fd(20)=232
    d_filterc = default_cfg[SCALAR_OFF + 1]
    d_workmd  = default_cfg[SCALAR_OFF + 2]
    print(f"  打包大小: {len(default_cfg)}B (期望 {CAN_CFG_SIZE}B)")
    print(f"  magic=0x{struct.unpack_from('<H', default_cfg, 0)[0]:04X}  "
          f"filter_count={d_filterc}  work_mode={d_workmd}")
    print(f"  classic=1Mbps prescaler=2 seg1=24 seg2=6 sjw=4")
    print(f"  FD=on 5Mbps fd_mode=ISO tdc=on  fast_prescaler={default_cfg[220]}")
    print(f"  filter[0]: id=0 mask=0x1FFFFFFF id_type=2 (STD+EXT 全接收)")

    # ---- 14. CAN_TYPE_SET_CFG —— 按 can_cfg_default() 写完整配置到 EEPROM ----
    # 已知限制: 固件 can_cfg_set_all() 同步阻塞执行 EEPROM write + can_reinit,
    # USB RX 线程全程被卡, 主机端读 IN EP 必 timeout. 这里只 fire-and-forget,
    # 不回读 (回读需要拔插设备后再跑一次 GET_CFG).
    print("\n" + "=" * 60)
    print("测试 14: SET_CFG —— 写完整 can_cfg_t (239B) 到 EEPROM")
    print("  数据来源: hardware/src/can.c can_cfg_default()")
    print("  ⚠️ 固件 SET_CFG 同步阻塞 EEPROM+reinit, 发完后 USB RX 线程会卡 ~500ms")
    print("  策略: fire-and-forget, 不测回读")
    print("=" * 60)
    default_cfg = make_default_can_cfg()

    SCALAR_OFF = 4 + 192 + 16 + 20   # header(4)+filter[16](192)+classic(16)+fd(20)=232
    d_filterc = default_cfg[SCALAR_OFF + 1]
    d_workmd  = default_cfg[SCALAR_OFF + 2]
    print(f"  打包大小: {len(default_cfg)}B (期望 {CAN_CFG_SIZE}B)")
    print(f"  magic=0x{struct.unpack_from('<H', default_cfg, 0)[0]:04X}  "
          f"filter_count={d_filterc}  work_mode={d_workmd}")
    print(f"  classic=1Mbps prescaler=2 seg1=24 seg2=6 sjw=4")
    print(f"  FD=on 5Mbps fd_mode=ISO tdc=on  fast_prescaler={default_cfg[220]}")

    # 这里不能用 canx/canx_retry — 它们会尝试读 IN EP, 但固件 SET_CFG 同步阻塞期间
    # OUT FIFO 消费不动, host 第二次 write 就 timeout. 只写一次.
    ok_fire = can_fire(dev, CAN_TYPE_SET_CFG, default_cfg)
    results.append(("SET_CFG USB OUT", ok_fire))
    print(f"  SET_CFG fire-and-forget: {'✅ OUT 发送成功 → EEPROM 正在写入, USB RX 线程会被卡住一小会儿' if ok_fire else '❌ OUT 发送失败'}")

    if ok_fire:
        print(f"  sleep 3s 让固件跑完 EEPROM + can_reinit + USB 恢复 ...")
        time.sleep(3.0)

        # 探测 USB 是否恢复
        probe_ok = False
        for pi in range(1, 4):
            print(f"  USB 探测 (GET_CFG, 尝试 {pi}/3)...")
            try:
                probe_tx = build_frame(PROTO_PORT_CAN_MASK, CAN_TYPE_GET_CFG, b'')
                dev.write(OUT_EP, probe_tx, 1000)
                time.sleep(0.05)
                try:
                    probe_raw = bytes(dev.read(IN_EP, 512, 1000))
                except usb.core.USBError:
                    probe_raw = b''
                if len(probe_raw) >= 6:
                    probe_resp = parse_frame(probe_raw)
                    if probe_resp and len(probe_resp[2]) == CAN_CFG_SIZE:
                        probe_ok = True
                        cfg = parse_can_cfg(probe_resp[2])
                        if cfg:
                            match = (
                                cfg['magic'] == CAN_EEPROM_MAGIC and
                                cfg['filter_count'] == 1 and
                                cfg['work_mode'] == CAN_WORK_MD_NORMAL and
                                cfg['classic'] == (2, 24, 6, 4) and
                                cfg['fd_enable'] == 1 and
                                cfg['fd_mode'] == 1 and
                                cfg['port_mask'] == PROTO_PORT_USB_MASK and
                                cfg['crc_ok']
                            )
                            print(f"  ✅ USB 已恢复, EEPROM 关键字段 {'✅ 一致' if match else '❌ 不一致'}")
                            results.append(("SET_CFG EEPROM 写入验证", match))
                            break
            except usb.core.USBError as e:
                print(f"    USB 出错: {e}")
            time.sleep(0.5)
        if not probe_ok:
            print(f"  ❌ USB 探测失败, 设备可能仍在忙. 可以拔插设备后单独跑 GET_CFG 验证.")
            results.append(("SET_CFG EEPROM 写入验证", False))
    else:
        print(f"  ❌ SET_CFG 都没发出去")
        results.append(("SET_CFG EEPROM 写入验证", False))

    # ---- 15. 加密传输序列: CREATE_IV → TX_IV → SET_ENCRYPT=1 → 3 轮 × 3 种 CAN 包 ----
    # 固件侧: handle_can(TYPE_TX_DATA) 中 can_cfg_get_encrypt()==1 时
    #         调 aes_encrypt_decrypt(payload+6, tx.au8Data, AES_EX_DIR_ENCRYPT, data_len)
    # 本测试只 fire-and-forget TX_DATA (固件 (void)can_tx 不回 USB ACK),
    # 记录明文 payload 供 CAN 分析仪抓密文后对照解密验证.
    print("\n" + "=" * 60)
    print("测试 15: 加密传输序列 (CREATE_IV → TX_IV → 加密发包)")
    print("  目的: 用第三方工具解密验证 AES 加密是否正确")
    print("  CAN 分析仪请抓 CAN ID=0x100 / 0x200 / 0x300 的密文帧")
    print("=" * 60)

    # Step 1: 先确保加密开关是 OFF (测试 3-4 已经跑过, 保险起见)
    _drain_in(dev)
    resp = canx(dev, CAN_TYPE_SET_ENCRYPT, b'\x00', verbose=False)
    if resp and ack_byte(resp) == USB_ERR_OK:
        print("  Step 0: SET_ENCRYPT=0 (确认加密已关闭) ✅")
    else:
        print("  Step 0: SET_ENCRYPT=0 跳过 (无回包, 继续)")

    # Step 2: USB port CREATE_IV —— 固件用 TRNG 生成 AES IV 存 RAM
    _drain_in(dev)
    tx_create = build_frame(PROTO_PORT_USB_MASK, USB_TYPE_CREATE_IV, b'')   # port=bit0, USB_TYPE_CREATE_IV
    try:
        dev.write(OUT_EP, tx_create, TIMEOUT)
        time.sleep(0.05)
        raw = bytes(dev.read(IN_EP, 512, TIMEOUT))
        resp_create = parse_frame(raw)
    except usb.core.USBError as e:
        print(f"  Step 1 USB CREATE_IV: USB 出错 {e}")
        resp_create = None
    ok_create = (ack_byte(resp_create) == USB_ERR_OK) if resp_create else False
    print(f"  Step 1 USB CREATE_IV: {'✅ OK' if ok_create else '❌ 失败'}")

    # Step 3: CAN port TX_IV —— 固件用 get_aes_iv() 拿 IV, 广播到 CAN ID=0x7FF
    ok_txiv = can_fire(dev, CAN_TYPE_TX_IV, b'')
    print(f"  Step 2 CAN TX_IV     : {'✅ OUT 写入 (IV 广播到 CAN ID=0x7FF)' if ok_txiv else '❌ 失败'}")
    time.sleep(0.1)   # 等 IV 帧上 CAN 总线

    # Step 4: SET_ENCRYPT=1 —— 固件 can_cfg_set_encrypt(1) 改 RAM + 写 EEPROM
    _drain_in(dev)
    resp = canx(dev, CAN_TYPE_SET_ENCRYPT, b'\x01')
    ok_enc = (ack_byte(resp) == USB_ERR_OK) if resp else False
    print(f"  Step 3 SET_ENCRYPT=1 : {'✅ OK (后续 TX_DATA 会 AES 加密)' if ok_enc else '❌ 失败'}")
    time.sleep(0.05)

    # Step 5: 每种 CAN 包只发一次, 明文用纯 ASCII 字符串 (第三方解密工具只能吃字符串)
    PLAINTEXTS = [
        # (label, can_id, ide, rtr, fdf, brs, plain_str)
        ("Classic CAN 标准帧 8B",              0x100, 0, 0, 0, 0, "HelloCAN"),
        ("CAN-FD 64B (仲裁 1M / 数据 5M)",      0x200, 0, 0, 1, 0, "ThisIsACANFDFrameWith64BytesPayloadForAesTest!!!"),
        ("CAN-FD + BRS 64B",                  0x300, 0, 0, 1, 1, "BRSFastSpeedTestABCDEFGHIJKLMNOPQRSTUVWXYZ012345"),
    ]

    print(f"\n  Step 4 加密发包: 每种 CAN 包只发一次, 明文为 ASCII 字符串 (第三方解密工具直接可用):")
    for label, cid, ide, rtr, fdf, brs, s in PLAINTEXTS:
        print(f"    ID=0x{cid:03X} {label}: \"{s}\"  ({len(s)}B)")

    tx_ok_all = True
    for label, cid, ide, rtr, fdf, brs, s in PLAINTEXTS:
        pt = s.encode('ascii')
        id_bytes = struct.pack('<I', cid)
        flags = (ide & 0x01) | ((rtr & 0x01) << 1) | ((fdf & 0x01) << 2) | ((brs & 0x01) << 3)
        tx_payload = id_bytes + bytes([flags, len(pt)]) + pt
        ok = can_fire(dev, TYPE_TX_DATA, tx_payload)
        tx_ok_all = tx_ok_all and ok
        tag = f"ID=0x{cid:03X} {label:30s}"
        print(f"    {'✅' if ok else '❌'} {tag}  plain=\"{s}\"  ({len(pt)}B)")
        time.sleep(0.05)   # 5ms 间隔, 让分析仪能分开抓

    results.append(("加密传输序列 OUT", tx_ok_all))

    # Step 6: 关闭加密 (恢复默认)
    _drain_in(dev)
    resp = canx(dev, CAN_TYPE_SET_ENCRYPT, b'\x00', verbose=False)
    if resp and ack_byte(resp) == USB_ERR_OK:
        print(f"\n  Step 5 SET_ENCRYPT=0 ✅ (已恢复)")
    else:
        print(f"\n  Step 5 SET_ENCRYPT=0 跳过")

    if ok_create and ok_txiv and ok_enc and tx_ok_all:
        print("\n  📋 CAN 分析仪对照指南:")
        print("    1. 先抓 IV 广播帧  ID=0x7FF DLC=10 (10B = AES IV)")
        print("    2. 抓 3 种密文帧, 解密后应为以下 ASCII 字符串:")
        print('       ID=0x100  Classic CAN  DLC=8   → "HelloCAN"')
        print('       ID=0x200  CAN-FD       DLC=15  → "ThisIsACANFDFrameWith64BytesPayloadForAesTest!!!"')
        print('       ID=0x300  CAN-FD+BRS   DLC=15  → "BRSFastSpeedTestABCDEFGHIJKLMNOPQRSTUVWXYZ012345"')
        print("    3. 加密只作用于 data 段 (CAN payload), ID/IDE/RTR/FDF/BRS/仲裁段原样发送")
        print("    4. 每种帧只发一次, 方便单次抓取比对")

    # ---- 汇总 ----
    close_dev(dev)
    print("\n" + "=" * 60)
    print("测试汇总")
    print("=" * 60)
    passed = sum(1 for _, ok in results if ok)
    total = len(results)
    for name, ok in results:
        mark = "✅" if ok else "❌"
        print(f"  {mark}  {name}")
    print(f"\n  总计: {passed}/{total} 通过")
    if passed == total:
        print("  🎉 全部通过!")
    else:
        print(f"  ⚠️  {total - passed} 项失败")

if __name__ == '__main__':
    main()
