#!/usr/bin/env python3
"""
USB 端口测试脚本 —— 覆盖 handle_usb() 全部分支 (port_mask 包含 bit0)
不触发 EEPROM 写入: 默认只跑 GET_INFO / CREATE_IV / RESET
SET_DESC_CFG 用 `--set-desc` 参数显式开启
"""
import usb.core
import usb.util
import struct
import time
import sys
import argparse

# ========== 设备 ==========
VID, PID = 0x2E88, 0x574A
OUT_EP = 0x01
IN_EP  = 0x81
TIMEOUT = 1000

# ========== 协议常量 (usb_box_proto.h) ==========
# PORT 位图
PROTO_PORT_USB_MASK = 0x01     # bit0: 转发给 USB (handle_usb)

# USB 专属命令 (type 0x00~0x0F)
USB_TYPE_GET_INFO     = 0x00
USB_TYPE_SET_DESC_CFG = 0x01
USB_TYPE_SET_AES_KEY  = 0x02
USB_TYPE_CREATE_IV    = 0x03
USB_TYPE_FLASH_READ   = 0x04
USB_TYPE_FLASH_WRITE  = 0x05
USB_TYPE_REBOOT       = 0x0F   # 旧名 RESET, 改名为 REBOOT

MULTI_PORT_ADDR_BASE  = 0xF0   # >= 此值的 type 允许多 port

USB_ERR_OK           = 0x00
USB_ERR_UNKNOWN_TYPE = 0x01
USB_ERR_LENGTH       = 0x02
USB_ERR_PARAM        = 0x03
USB_ERR_HW           = 0x06

ERR_STR = {
    0x00: "OK",
    0x01: "UNKNOWN_TYPE",
    0x02: "LENGTH",
    0x03: "PARAM",
    0x06: "HW",
}

# ========== usb_desc_cfg_t 布局 (hardware/inc/usb_dev_desc.h) ==========
LEN_MAN  = 31
LEN_PROD = 63
LEN_SN   = 31
LEN_CFG  = 31
LEN_INTF = 47
DESC_SIZE = 226   # sizeof(usb_desc_cfg_t) = 225旧 + rfu[1]

USB_DESC_MAGIC   = 0x574A   # 'W''J'
USB_DESC_VERSION = 2


# ========== USB 协议工具 ==========
def crc8(data):
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xFF if (crc & 0x80) else (crc << 1) & 0xFF
    return crc

def crc16_ccitt(data):
    """HC32F472 硬件 CRC16 = CRC-16/X25 (poly=0x1021, init=0xFFFF, 反射, 最终 XOR 0xFFFF)"""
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


# ========== usb_desc_cfg_t 打包 / 解析 ==========
def pack_desc(vid, pid, langid, man, prod, sn, cfg, intf):
    """构造一份合法的 usb_desc_cfg_t (magic=0x574A version=2, CRC-16/X25)"""
    buf = bytearray(DESC_SIZE)
    # header: magic(u16) + version(u8) + reserved(u8) + vid(u16) + pid(u16) + langid(u16) = 10B
    struct.pack_into('<HBBHHH', buf, 0, USB_DESC_MAGIC, USB_DESC_VERSION, 0, vid, pid, langid)
    off = 10
    fields = [
        ('man', LEN_MAN, man), ('prod', LEN_PROD, prod),
        ('sn', LEN_SN, sn), ('cfg', LEN_CFG, cfg), ('intf', LEN_INTF, intf),
    ]
    for name, max_len, s in fields:
        if isinstance(s, str):
            s = s.encode('ascii', errors='replace')
        s = s[:max_len]
        buf[off] = len(s); off += 1
        buf[off:off + max_len + 1] = s + b'\x00' * (max_len + 1 - len(s))
        off += max_len + 1
    buf[off] = 0; off += 1   # rfu[1]
    crc = crc16_ccitt(bytes(buf[:DESC_SIZE - 2]))
    struct.pack_into('<H', buf, off, crc)
    return bytes(buf)

def parse_desc(raw):
    """解析 usb_desc_cfg_t (226B)"""
    raw = bytes(raw)
    if len(raw) < DESC_SIZE:
        return None
    magic, version, reserved, vid, pid, langid = struct.unpack_from('<HBBHHH', raw, 0)
    off = 10; result = {}
    for name, max_len in [('man', LEN_MAN), ('prod', LEN_PROD),
                          ('sn', LEN_SN), ('cfg', LEN_CFG), ('intf', LEN_INTF)]:
        ln = raw[off]; off += 1
        s = raw[off:off + max_len + 1].split(b'\x00')[0].decode('ascii', errors='replace')
        off += max_len + 1
        result[name] = s
        result[f'len_{name}'] = ln
    rfu = raw[off]; off += 1   # rfu[1]
    crc_stored = struct.unpack_from('<H', raw, off)[0]
    crc_calc = crc16_ccitt(raw[:DESC_SIZE - 2])
    return {
        'magic': magic, 'version': version, 'reserved': reserved,
        'vid': vid, 'pid': pid, 'langid': langid,
        'rfu': rfu,
        **result,
        'crc_stored': crc_stored, 'crc_calc': crc_calc,
        'crc_ok': crc_stored == crc_calc,
    }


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
    """非阻塞式 drain IN EP 残留, 避免回包错位"""
    for _ in range(5):
        try:
            _ = bytes(dev.read(IN_EP, 512, 50))
        except usb.core.USBError:
            break

def usbx(dev, typ, payload=b'', timeout=TIMEOUT, verbose=True):
    """发一帧 USB port 命令 (port_mask=bit0), 并尝试读回包"""
    _drain_in(dev)
    tx = build_frame(PROTO_PORT_USB_MASK, typ, payload)
    try:
        dev.write(OUT_EP, tx, timeout)
    except usb.core.USBError as e:
        if verbose:
            print(f"  [USB OUT 写入失败] {e}")
        return None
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

def usbx_retry(dev, typ, payload=b'', retries=3, timeout=TIMEOUT,
               retry_wait=0.5, verbose=True):
    """usbx 带重试 —— SET_DESC_CFG 会触发 EEPROM 写"""
    for attempt in range(1, retries + 1):
        if verbose:
            print(f"  → 尝试 {attempt}/{retries} (timeout={timeout}ms)...")
        time.sleep(retry_wait)
        try:
            _ = bytes(dev.read(IN_EP, 512, 100))
        except Exception:
            pass
        resp = usbx(dev, typ, payload, timeout=timeout, verbose=verbose)
        if resp is not None:
            return resp
        if verbose and attempt < retries:
            print(f"  ↳ 失败, sleep {retry_wait}s 后重试")
    return resp

def usbx_fire(dev, typ, payload=b'', timeout=TIMEOUT):
    """fire-and-forget, 只 write 不 read"""
    tx = build_frame(PROTO_PORT_USB_MASK, typ, payload)
    try:
        dev.write(OUT_EP, tx, timeout)
        return True
    except usb.core.USBError as e:
        print(f"  [USB OUT 写入失败] {e}")
        return False

def ack_byte(resp):
    if resp is None:
        return None
    _, _, pl = resp
    return pl[0] if pl else None

def show_resp(resp):
    if resp is None:
        return "NO-RESP"
    p, t, pl = resp
    return f"port=0x{p:02X} type=0x{t:02X} payload[{len(pl)}]={pl.hex()}"


# ========== 固件版本号解析 ==========
def parse_fw_version(u32):
    """固件 FW_VERSION 用 11+11+10 bit 打包 major.minor.patch"""
    major = (u32 >> 22) & 0x3FF
    minor = (u32 >> 11) & 0x7FF
    patch = u32 & 0x7FF
    return major, minor, patch


# ========== 测试入口 ==========
def main():
    parser = argparse.ArgumentParser(description="USB 端口测试脚本 (port_mask=bit0)")
    parser.add_argument("--set-desc", action="store_true",
                        help="执行 SET_DESC_CFG + RESET (会改 EEPROM, 默认跳过)")
    parser.add_argument("--reset-only", action="store_true",
                        help="只发 RESET 不跑其他测试")
    args = parser.parse_args()

    dev = open_dev()
    if dev is None:
        print(f"❌ 找不到设备 VID=0x{VID:04X} PID=0x{PID:04X}")
        sys.exit(1)
    print("✅ 设备已连接")

    results = []

    # ---- RESET ONLY ----
    if args.reset_only:
        print("\n发 REBOOT (type=0x0F)...")
        usbx_fire(dev, USB_TYPE_REBOOT)
        close_dev(dev)
        print("✅ 复位命令已发送, 等待重枚举...")
        return

    # ---- 1. GET_INFO (type=0x00) ----
    print("\n" + "=" * 60)
    print("测试 1: GET_INFO  ——  读固件版本 + USB 描述符 (EEPROM→RAM)")
    print("=" * 60)
    resp = usbx(dev, USB_TYPE_GET_INFO, b'')
    if resp is not None:
        _, _, payload = resp
        ok1 = len(payload) >= 4
        if ok1:
            fw_ver = struct.unpack('<I', payload[:4])[0]
            major, minor, patch = parse_fw_version(fw_ver)
            print(f"  FW_VERSION : {major}.{minor}.{patch}  (raw=0x{fw_ver:08X})")

            desc_raw = payload[4:]
            print(f"  desc 长度  : {len(desc_raw)}B  (期望 {DESC_SIZE}B)")
            ok2 = (len(desc_raw) >= DESC_SIZE)
            if ok2:
                d = parse_desc(desc_raw)
                if d:
                    print(f"  magic/ver  : 0x{d['magic']:04X} / {d['version']}  "
                          f"{'✅' if d['magic'] == USB_DESC_MAGIC and d['version'] == USB_DESC_VERSION else '⚠️'}")
                    print(f"  VID/PID    : 0x{d['vid']:04X} / 0x{d['pid']:04X}")
                    print(f"  langid     : 0x{d['langid']:04X}")
                    print(f"  man        : {d['man']}  ({d['len_man']}B)")
                    print(f"  prod       : {d['prod']}  ({d['len_prod']}B)")
                    print(f"  sn         : {d['sn']}  ({d['len_sn']}B)")
                    print(f"  cfg        : {d['cfg']}  ({d['len_cfg']}B)")
                    print(f"  intf       : {d['intf']}  ({d['len_intf']}B)")
                    print(f"  CRC16      : stored=0x{d['crc_stored']:04X} calc=0x{d['crc_calc']:04X}  "
                          f"{'✅ OK' if d['crc_ok'] else '❌ MISMATCH'}")
                    ok3 = d['crc_ok'] and d['magic'] == USB_DESC_MAGIC and d['version'] == USB_DESC_VERSION
                    results.append(("GET_DESC 完整", ok3))
                else:
                    print(f"  ❌ parse_desc 失败")
                    results.append(("GET_DESC parse", False))
            else:
                print(f"  ❌ desc 不完整, 只有 {len(desc_raw)}B")
                results.append(("GET_DESC 长度", False))
        else:
            print(f"  ❌ payload 太短, 只有 {len(payload)}B")
            results.append(("GET_INFO 长度", False))
    else:
        print(f"  ❌ 无回包: {show_resp(resp)}")
        results.append(("GET_INFO", False))

    # ---- 2. GET_INFO 带错误长度 ----
    print("\n" + "=" * 60)
    print("测试 2: GET_INFO 非法 payload (plen≠0) —— 应返回 ERR_LENGTH")
    print("=" * 60)
    resp = usbx(dev, USB_TYPE_GET_INFO, b'\x01')
    ack = ack_byte(resp)
    print(f"  {show_resp(resp)}")
    ok = (ack == USB_ERR_LENGTH)
    results.append(("GET_INFO bad plen", ok))
    print(f"  → {'✅ ERR_LENGTH 正确' if ok else f'❌ 期望 ERR_LENGTH 实际 {ack}'}")

    # ---- 3. CREATE_IV (type=0x12) ----
    print("\n" + "=" * 60)
    print("测试 3: CREATE_IV —— 生成 AES-CTR IV")
    print("=" * 60)
    resp = usbx(dev, USB_TYPE_CREATE_IV, b'')
    ack = ack_byte(resp)
    print(f"  {show_resp(resp)}")
    ok = (ack == USB_ERR_OK)
    results.append(("CREATE_IV", ok))
    print(f"  → {'✅ OK' if ok else f'❌ 期望 OK 实际 {ack}'}")

    # ---- 3.5 SET_AES_KEY 写全 0xFF (type=0x13) ----
    print("\n" + "=" * 60)
    print("测试 3.5: SET_AES_KEY 写 16 字节 0xFF —— 看能否成功,Flash 应该不被破坏")
    print("=" * 60)
    key_ff = b'\xFF' * 16
    resp = usbx(dev, USB_TYPE_SET_AES_KEY, key_ff)
    ack = ack_byte(resp)
    print(f"  payload  = 16 x 0xFF  ({key_ff.hex()})")
    print(f"  {show_resp(resp)}")
    if ack == USB_ERR_OK:
        print(f"  → ✅ 返回 OK (efm_flash_write 允许写 0xFF,Flash 保持擦除态)")
    elif ack == USB_ERR_PARAM:
        print(f"  → ❌ 返回 PARAM (efm_flash_write 拒绝了,OTP 保护生效)")
    else:
        print(f"  → ??? ack=0x{ack:02X}")
    print(f"  → 请用 Debug 观察 RESERVED_CFG_ADDR (0x0007FFE0) 处 Flash 是否仍为 0xFF")
    results.append(("SET_AES_KEY 0xFF", ack == USB_ERR_OK))

    # ---- 4. SET_DESC_CFG (type=0x10) —— 默认跳过, 用 --set-desc 开启 ----
    if args.set_desc:
        print("\n" + "=" * 60)
        print("测试 4: SET_DESC_CFG —— 写 USB 描述符到 EEPROM")
        print("  ⚠️ 会修改 EEPROM, CRC 会重算")
        print("=" * 60)

        # 先 GET_INFO 拿当前 sn 保留(UID 派生的, 别回退默认)
        resp = usbx(dev, USB_TYPE_GET_INFO, b'', verbose=False)
        cur_sn = None
        if resp and len(resp[2]) >= 4 + DESC_SIZE:
            cd = parse_desc(resp[2][4:])
            if cd:
                cur_sn = cd['sn']

        new_desc = pack_desc(
            vid=VID,
            pid=PID,
            langid=0x0409,           # USB_DESC_DEF_LANGID (英语美国)
            man="XHSC",              # USB_DESC_DEF_MAN
            prod="USB-Box",          # USB_DESC_DEF_PROD
            sn=cur_sn or "DEFAULTSN", # 保留当前, 没就用占位
            cfg="USB-Box Config",    # USB_DESC_DEF_CFG
            intf="USB-Box Interface", # USB_DESC_DEF_INTF
        )
        calc_crc = crc16_ccitt(new_desc[:DESC_SIZE - 2])
        print(f"  desc size : {len(new_desc)}B (期望 {DESC_SIZE}B)")
        print(f"  magic/ver : 0x{struct.unpack_from('<H', new_desc, 0)[0]:04X} / {new_desc[2]}")
        print(f"  VID/PID   : 0x{VID:04X} / 0x{PID:04X}")
        print(f"  CRC16     : 0x{calc_crc:04X}")

        # fire-and-forget 发, 因为 EEPROM 写期间 USB RX 线程会卡
        ok_fire = usbx_fire(dev, USB_TYPE_SET_DESC_CFG, new_desc)
        results.append(("SET_DESC_CFG USB OUT", ok_fire))
        print(f"  → {'✅ OUT 发送成功, EEPROM 写入中...' if ok_fire else '❌ OUT 发送失败'}")

        if ok_fire:
            time.sleep(3.0)

            # 发 REBOOT 让 EEPROM 新配置生效
            print(f"\n  发 REBOOT (type=0x0F)...")
            usbx_fire(dev, USB_TYPE_REBOOT)
            close_dev(dev)
            print(f"  ✅ 复位已发送, 等待重枚举...")

            # 等待重枚举, 重新打开设备
            new_dev = None
            for i in range(10):
                time.sleep(1.0)
                new_dev = open_dev()
                if new_dev:
                    print(f"  ✅ 设备已重枚举 (等了 {i+1}s)")
                    break
                print(f"  等待重枚举 ({i+1}/10)...")
            if new_dev is None:
                print(f"  ❌ 设备重枚举失败")
                results.append(("SET_DESC_CFG 生效", False))
            else:
                dev = new_dev
                # 重跑 GET_INFO 验证
                _drain_in(dev)
                resp = usbx(dev, USB_TYPE_GET_INFO, b'')
                if resp and len(resp[2]) >= 4 + DESC_SIZE:
                    d = parse_desc(resp[2][4:])
                    if d:
                        match = (d['vid'] == VID and d['pid'] == PID and
                                 d['magic'] == USB_DESC_MAGIC and d['version'] == USB_DESC_VERSION and
                                 d['crc_ok'])
                        print(f"\n  --- 验证结果 ---")
                        print(f"  VID    = 0x{d['vid']:04X}  {'✅' if d['vid'] == VID else '❌'}")
                        print(f"  PID    = 0x{d['pid']:04X}  {'✅' if d['pid'] == PID else '❌'}")
                        print(f"  man    = {d['man']}  {'✅' if d['man'] == 'XHSC' else '❌'}")
                        print(f"  prod   = {d['prod']}  {'✅' if d['prod'] == 'USB-Box' else '❌'}")
                        print(f"  cfg    = {d['cfg']}  {'✅' if d['cfg'] == 'USB-Box Config' else '❌'}")
                        print(f"  intf   = {d['intf']}  {'✅' if d['intf'] == 'USB-Box Interface' else '❌'}")
                        print(f"  CRC16  = 0x{d['crc_stored']:04X} calc=0x{d['crc_calc']:04X} {'✅ OK' if d['crc_ok'] else '❌ MISMATCH'}")
                        results.append(("SET_DESC_CFG 生效", match))
                    else:
                        results.append(("SET_DESC_CFG 生效", False))
                else:
                    results.append(("SET_DESC_CFG 生效", False))
    else:
        print("\n  (SET_DESC_CFG 跳过, 用 --set-desc 开启)")

    # ---- 5. 未知 type ----
    print("\n" + "=" * 60)
    print("测试 5: 未知 type=0x99 —— 应返回 ERR_UNKNOWN_TYPE")
    print("=" * 60)
    resp = usbx(dev, 0x99, b'')
    ack = ack_byte(resp)
    print(f"  {show_resp(resp)}")
    ok = (ack == USB_ERR_UNKNOWN_TYPE)
    results.append(("UNKNOWN_TYPE", ok))
    print(f"  → {'✅ ERR_UNKNOWN_TYPE 正确' if ok else f'❌ 期望 UNKNOWN_TYPE 实际 {ack}'}")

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
