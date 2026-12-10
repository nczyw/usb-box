# Rayyi MultiLink USB-Box — USB 协议

> **USB**: VID=`0x2E88` PID=`0x574A` · OUT=`0x01` · IN=`0x81`

---

## 1. 帧格式 (全部小端)

``` text
偏移  长度  字段
0     1     magic     固定 0xAA
1     1     port      端口位图 (见 §3)
2     1     type      命令/事件/数据 (见 §3)
3     2     len       payload 字节数, 0..256
5     N     payload   载荷
5+N   1     crc8      poly=0x07 init=0, 计算范围=magic..payload
```

帧总长 = `5 + len + 1`, 最大 262 字节。CRC 错的帧被丢弃, 主机靠超时重发。

---

## 2. CRC 参数

### 2.1 USB 帧 CRC8 (软件实现)

用于 USB 帧尾校验, 纯软件计算, 不经过硬件 CRC 模块。

| 参数 | 值 |
| ------ | ----- |
| 多项式 | `0x07` |
| 初始值 | `0x00` |
| 输入反射 | ❌ |
| 输出反射 | ❌ |
| 最终 XOR | `0x00` |

```python
def crc8(data: bytes) -> int:
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xFF if (crc & 0x80) else (crc << 1) & 0xFF
    return crc
```

### 2.2 EEPROM CRC16

| 参数 | 值 |
| ------ | ----- |
| 标准名 | **CRC-16/X25** (也叫 CRC-16/IBM) |
| 多项式 | `0x1021` (硬件固定, 不可改) |
| 初始值 | `0xFFFF` |
| 输入反射 | ✅ |
| 输出反射 | ✅ |
| 最终 XOR | `0xFFFF` |

**⚠️ 注意**: 与常见的 "CRC16-CCITT-FALSE" (poly=0x1021, init=0xFFFF, **无反射**) 结果不同, 不要搞混。

```python
def crc16_x25(data: bytes) -> int:
    """HC32F472 硬件 CRC16 等效实现"""
    def reflect8(b: int) -> int:
        r = 0
        for i in range(8):
            if b & (1 << i): r |= 1 << (7 - i)
        return r

    def reflect16(v: int) -> int:
        r = 0
        for i in range(16):
            if v & (1 << i): r |= 1 << (15 - i)
        return r

    crc = 0xFFFF
    for b in data:
        crc ^= reflect8(b) << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if (crc & 0x8000) else (crc << 1) & 0xFFFF
    return reflect16(crc) ^ 0xFFFF

def build_frame(port, typ, payload=b''):
    body = bytes([0xAA, port, typ]) + struct.pack('<H', len(payload)) + payload
    return body + bytes([crc8(body)])
```

---

## 3. type 分区 & 端口 port

### 3.1 type 分区表

type 字段**按值域分区**, 同一 type 值在全局唯一, 不再依赖 port 隔离语义。

| type 范围 | 归属 | 方向 | 允许多 port? |
| --- | --- | --- | --- |
| **0x00~0x0F** | USB 专属命令 | HOST → 设备 | ❌ 严格单 port |
| **0x10~0x1F** | CAN 专属命令 | HOST → 设备 | ❌ 严格单 port |
| **0xE0~0xEF** | CAN 主动事件 | 设备 → HOST | — 设备主动发, 不走分发 |
| **0xF0~0xFF** | **透传数据** | 双向 | ✅ 允许多 port |

`MULTI_PORT_ADDR_BASE = 0xF0`, type ≥ 此值才支持多 port 转发。
命令类 type 带多 port mask → 固件拒绝, 返回 `USB_ERR_PARAM`。

### 3.2 端口 port (位图)

一个字节的 **8 个 bit 各自代表一个转发端口**。

- **命令类 type (0x00~0x1F)**: port_mask 只能有 **1 个 bit**, 指定命令发给哪个端口
- **透传类 type (0xF0+)**: port_mask 可以同时置多个 bit, 同一份数据广播到多个物理端口
- **设备主动上报帧 (0xE0~0xEF)**: port_mask 表示**数据来源端口** (单 bit)

| bit | 值 | 宏 | 实现 |
| --- | --- | --- | --- |
| 0 | `0x01` | PROTO_PORT_USB_MASK | ✅ USB / handle_usb (设备本地命令) |
| 1 | `0x02` | PROTO_PORT_CAN_MASK | ✅ CAN / CAN-FD |
| 2 | `0x04` | PROTO_PORT_RS232_1_MASK | 预留 |
| 3 | `0x08` | PROTO_PORT_RS232_2_MASK | 预留 |
| 4 | `0x10` | PROTO_PORT_RS485_MASK | 预留 |
| 5 | `0x20` | PROTO_PORT_LIN_MASK | 预留 |
| 6 | `0x40` | PROTO_PORT_SPI_MASK | 预留 |
| 7 | `0x80` | PROTO_PORT_I2C_MASK | 预留 |

**port=0** 非法, 固件返回 `USB_ERR_PARAM`。

---

## 4. ACK 错误码 (payload[0])

所有命令 **成功或失败都回 ACK** (透传 TX_DATA 成功不回, 见 §8.1)。payload 只有 1 字节:

| 值 | 宏 | 含义 |
| --- | --- | --- |
| 0x00 | USB_ERR_OK | 成功 |
| 0x01 | USB_ERR_UNKNOWN_TYPE | switch default, 未知命令 |
| 0x02 | USB_ERR_LENGTH | payload 长度不匹配 |
| 0x03 | USB_ERR_PARAM | 参数内容非法 (can_cfg_check 失败等) |
| 0x04 | USB_ERR_NO_IV | AES IV 未生成, TX_IV 无法广播 |
| 0x05 | USB_ERR_CAN_BUS | CAN 总线层失败 (PTB TX 超时 / BusOff) |
| 0x06 | USB_ERR_HW | 硬件配置失败 (EEPROM / USB 描述符校验) |
| 0x07 | USB_ERR_NOT_IMPL | 端口/命令未实现 |

---

## 5. USB 专属命令 (type 0x00~0x0F)

> 命令类 type 严格单 port, port_mask 必须等于 `PROTO_PORT_USB_MASK` (0x01)。

### 5.1 GET_INFO — 读设备信息

| 请求 | |
| --- | --- |
| type | **0x00** |
| payload | 空 (len=0) |

**成功 payload** = 4 + sizeof(usb_desc_cfg_t) = 4 + 226 = **230B**:

| 偏移 | 长度 | 字段 |
| --- | --- | --- |
| 0 | 4 | fw_version (U32 LE) |
| 4 | 226 | usb_desc_cfg_t 原样拷贝 |

**例子** (hex):

``` text
请求  AA 01 00 00 00 XX    (port=0x01, type=0x00)
响应  AA 01 00 E6 00 [4B ver][226B desc] YY
```

---

### 5.2 SET_DESC_CFG — 写 USB 描述符

| 请求 | |
| --- | --- |
| type | **0x01** |
| payload | usb_desc_cfg_t = **226B** (packed, 强校验 magic/version) |

**响应**: USB_ERR_OK / USB_ERR_LENGTH / USB_ERR_PARAM / USB_ERR_HW

---

### 5.3 SET_AES_KEY — 设置 AES Key

| 请求 | |
| --- | --- |
| type | **0x02** |
| payload | **16B** (AES-128 key) |

**响应**: USB_ERR_OK / USB_ERR_PARAM

---

### 5.4 CREATE_IV — 生成 AES-CTR IV

| 请求 | |
| --- | --- |
| type | **0x03** |
| payload | 空 |

**响应**: ACK=0x00。PC **永远看不到 IV 内容** (安全设计, 仅内部使用)。

---

### 5.5 FLASH_READ — 读 Flash (量产工具用)

| 请求 | |
| --- | --- |
| type | **0x04** |
| payload | 见量产工具协议 (略) |

---

### 5.6 FLASH_WRITE — 写 Flash (量产工具用)

| 请求 | |
| --- | --- |
| type | **0x05** |
| payload | 见量产工具协议 (略) |

---

### 5.7 REBOOT — 软件复位

| 请求 | |
| --- | --- |
| type | **0x0F** |
| payload | 空 |

**响应**: ACK 后 20ms 执行 `NVIC_SystemReset()`。PC 等 3~5s 重新枚举。

---

## 6. CAN 专属命令 (type 0x10~0x1F)

> 命令类 type 严格单 port, port_mask 必须等于 `PROTO_PORT_CAN_MASK` (0x02)。

### 6.1 GET_CFG — 读 CAN 配置

| 请求 | |
| --- | --- |
| type | **0x10** |
| payload | 空 (len=0) |

**成功 payload** = can_cfg_t 原样 = **239B**。结构体布局见 §9。  
**错误**: USB_ERR_LENGTH / USB_ERR_UNKNOWN_TYPE / USB_ERR_HW

---

### 6.2 SET_CFG — 写 CAN 配置

| 请求 | |
| --- | --- |
| type | **0x11** |
| payload | can_cfg_t = **239B** |

固件执行顺序: `can_cfg_check → memcpy → save EEPROM → can_reinit()` (热重载 CAN 硬件)。  
**错误**: USB_ERR_LENGTH / USB_ERR_PARAM (check 失败) / USB_ERR_HW (EEPROM)

---

### 6.3 SET_ENCRYPT — CAN 加解密开关

| 请求 | |
| --- | --- |
| type | **0x12** |
| payload | **1B**: 只接受 **1=开**, 其他值全部视为 **关** |

**响应**: ACK。写 EEPROM 持久化。

---

### 6.4 TX_IV — 广播 IV 到 CAN 总线

| 请求 | |
| --- | --- |
| type | **0x13** |
| payload | 空 |

固件行为: `get_aes_iv() → NULL 则返回 USB_ERR_NO_IV`; 否则组 CAN FD 帧 (ID=0x7FF, FDF=1, DLC=10, 数据=IV[16])。

**安全流程**: PC 先 CREATE_IV → 再 TX_IV → 网关自动广播给总线上所有从机。**IV 永远不出现在 USB payload 里**。

---

### 6.5 SET_REINIT — 软件重初始化 CAN

| 请求 | |
| --- | --- |
| type | **0x1F** |
| payload | 空 (len=0) |

固件行为: `NVIC_DisableIRQ → 清 TX/RX 队列 → FCG disable CAN → CAN_Init + filter + 中断配置 → 重新开中断`。热重载波特率/过滤器。

---

## 7. 事件帧 (type 0xE0~0xEF, 设备→HOST 主动上报)

> **设备 → HOST 单向上报**, 不由 HOST 请求触发。各物理端口的错误中断 / RX 中断里主动组帧、主动发送。  
> port_mask 表示**数据来源端口** (单 bit, 例 `PROTO_PORT_CAN_MASK` = 0x02)。  
> 0xE0~0xEF 为事件帧**总区间**, 当前只分配了 CAN:
>
> - **0xE0** = CAN 错误事件 (`CAN_TYPE_RX_EVENT`)
> - 0xE1~0xEF 预留: LIN/RS232/SPI/I2C 等其他物理端口的事件上报

### 7.1 CAN_TYPE_RX_EVENT — CAN 错误事件

| 方向 | 设备 → HOST |
| --- | --- |
| type | **0xE0** |
| payload | **3B**: `[err, cnt_lo, cnt_hi]` |

| payload 偏移 | 长度 | 字段 |
| --- | --- | --- |
| 0 | 1 | err: 错误类型 (0x01=Bit 0x02=Form 0x03=Stuff 0x04=ACK 0x05=CRC 0xFF=BusOff) |
| 1 | 2 | cnt LE: 自上次上报以来累计错误计数 |

---

## 8. 透传数据 (type 0xF0~0xFF, 允许多 port)

> **双向**: HOST 发 `TYPE_TX_DATA` → 设备按 port_mask 广播到多个物理端口;  
> 设备物理端口收到数据 → 主动发 `TYPE_RX_DATA` 上报给 HOST。  
> `MULTI_PORT_ADDR_BASE = 0xF0`, 命令类 type 带多 port mask 会被固件拒绝。

### 8.1 TYPE_TX_DATA — HOST→设备→物理端口

| 请求 | |
| --- | --- |
| type | **0xF0** |
| port_mask | 可以多 bit, 同一份 payload 广播到每个置位的物理端口 |
| payload | 总长 `6 + data_len` |

| 偏移 | 长度 | 字段 |
| --- | --- | --- |
| 0 | 4 | CAN ID LE (标准 11bit / 扩展 29bit) |
| 4 | 1 | **flags** 位域 (宏定义见 `usb_box_proto.h` `CAN_FLAG_*`) |
| | | bit0=`CAN_FLAG_IDE`  扩展帧 (0=标准 1=扩展) |
| | | bit1=`CAN_FLAG_RTR`  远程帧 (0=数据帧 1=远程帧, 远程帧 data 段忽略) |
| | | bit2=`CAN_FLAG_FDF`  CAN-FD (0=经典 CAN 1=CAN-FD) |
| | | bit3=`CAN_FLAG_BRS`  波特率切换 (仅 FDF=1 时有效) |
| 5 | 1 | **data_len** (0..64) |
| | | 经典 CAN: ≤ 8, 固件直接按此长度发送 |
| | | CAN-FD: ≤ 64, 固件按 `can_size_to_dlc` **向上取整**到合法 DLC |
| | | 例: HOST 发 9B → 固件自动 round up 到 12B payload (DLC=9) |
| | | 合法容量: 0/1/2/3/4/5/6/7/8/12/16/20/24/32/48/64 |
| 6 | data_len | 数据 |

**ACK 策略**: **永不回 ACK**, 完全 fire-and-forget

- payload 非法 (plen < 6, data_len 越界, DLC 无效) → **静默丢弃**
- port_mask 有未实现端口 → **静默丢弃**
- port_mask=0 (无转发目标) → **静默丢弃**
- 总线物理错误 (can_tx 超时 / BusOff) → 靠 `CAN_TYPE_RX_EVENT` (§7.1) 自然上报

PC 侧靠 CAN 总线自身仲裁确认 + RX_DATA (§8.2) 回读判断发送是否成功。

加密路径: `can_encrypt_enable=1` 时 AES-CTR 加密 data 段后再发 CAN。

**例子** — 发标准帧 ID=0x123, 8B 数据到 CAN:

``` text
请求  AA 02 F0 0E 00 23 01 00 00 00 00 08 01 02 03 04 05 06 07 08 XX
      port=0x02 type=0xF0 len=0x000E
      payload = [23 01 00 00](id=0x123 LE) [00](flags=std) [08](len) [01..08](data)
```

---

### 8.2 TYPE_RX_DATA — 物理端口→设备→HOST (主动上报)

| 方向 | 设备 → HOST |
| --- | --- |
| type | **0xF1** |
| port_mask | **来源端口** (单 bit, 例 `PROTO_PORT_CAN_MASK` = 0x02) |
| payload | 与 TX_DATA 相同: `ID(4) + flags(1) + data_len(1) + data(N)` |

**无请求**, 固件 CAN RX 中断里组帧上送。PC 应持续读 IN 端点。  
`can_encrypt_enable=1` 时固件自动解密 data 段后再上送。

---

## 9. can_cfg_t 布局 (239B, packed)

| 偏移 | 长度 | 字段 | 说明 |
| --- | --- | --- | --- |
| 0 | 2 | magic | = 0x4341 ('C''A') |
| 2 | 1 | version | = 0x01 |
| 3 | 1 | reserved | = 0 |
| 4 | 192 | filter[16] | 每条 12B (见 §9.1) |
| 196 | 16 | classic | 经典 CAN 仲裁段波特率 (见 §9.2) |
| 212 | 20 | fd | CAN-FD 配置 (见 §9.3) |
| 232 | 1 | can_clk_src | CLK_CANCLK_* 枚举, 默认 DIV2=1 |
| 233 | 1 | filter_count | 启用的 filter 数 (0..16) |
| 234 | 1 | work_mode | 0=Normal 1=Silent 2=ILB 3=ELB |
| 235 | 1 | can_encrypt_enable | 0/1 |
| 236 | 1 | port_mask | CAN 收到数据后转发到哪些端口 (默认 0x01=只发 USB) |
| 237 | 2 | crc | CRC-16/X25 (HC32F472 硬件, 见 §2.2), 覆盖 0..236 |

**单条 filter entry (12B)**:

| 偏移 | 长度 | 字段 |
| --- | --- | --- |
| 0 | 4 | id |
| 4 | 4 | mask (bit=1 忽略, bit=0 必须匹配) |
| 8 | 1 | id_type: 0=标准帧 1=扩展帧 2=双匹配 |
| 9 | 3 | rfu (写 0) |

**波特率 can_baud_cfg_t (16B)**:

| 偏移 | 长度 | 字段 | 合法范围 |
| --- | --- | --- | --- |
| 0 | 4 | prescaler | 1..256 |
| 4 | 4 | time_seg1 | 2..65 (仲裁段) / 2..17 (FD 数据段) |
| 8 | 4 | time_seg2 | 1..8 经典 / 1..32 FD 仲裁 / 1..8 FD 数据 |
| 12 | 4 | sjw | 1..8 经典 / 1..16 FD 仲裁 / 1..8 FD 数据 |

额外约束: `seg1 >= seg2 + gap` (仲裁段 gap=2, FD 数据 gap=1), `seg2 >= sjw`。

**CAN-FD 配置 can_fd_cfg_t (20B)**:

| 偏移 | 长度 | 字段 |
| --- | --- | --- |
| 0 | 16 | fast (can_baud_cfg_t, FD 数据段) |
| 16 | 1 | fd_enable: 0/1 |
| 17 | 1 | fd_mode: 0=博世 1=ISO |
| 18 | 1 | tdc_enable: 0/1 |
| 19 | 1 | rfu |

---

## 10. 默认值 (固件 can_cfg_default)

| 字段 | 值 |
| --- | --- |
| can_clk_src | CLK_CANCLK_SYSCLK_DIV2 (=1) |
| work_mode | 0 (Normal) |
| filter_count | 1 |
| filter[0] | id=0, mask=0x1FFFFFFF, id_type=2 (不过滤全收) |
| classic | prescaler=2, seg1=24, seg2=6, sjw=4 → 1Mbps, 采样 80% |
| fd | fd_enable=1, fd_mode=1(ISO), tdc_enable=1; fast: prescaler=1, seg1=9, seg2=3, sjw=3 → 5Mbps, 采样 75% |

---

## 11. EEPROM 分区

| 地址 | 大小 | 内容 |
| --- | --- | --- |
| 0x0000 | 239B | can_cfg_t |
| 0xFF00 | 226B | usb_desc_cfg_t |
