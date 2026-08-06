# Core and network register map

Application registers begin at address 36. The network extension occupies addresses 32–35.

## Standard core registers

| Address | Name | Type / count | Access | Purpose |
| ---: | --- | --- | --- | --- |
| 0 | `WHO_AM_I` | U16 × 1 | R | Device family identifier |
| 1 | `HW_VERSION_H` | U8 × 1 | R | Deprecated hardware version, high byte |
| 2 | `HW_VERSION_L` | U8 × 1 | R | Deprecated hardware version, low byte |
| 3 | `ASSEMBLY_VERSION` | U8 × 1 | R | Deprecated assembly version |
| 4 | `CORE_VERSION_H` | U8 × 1 | R | Deprecated core/protocol version, high byte |
| 5 | `CORE_VERSION_L` | U8 × 1 | R | Deprecated core/protocol version, low byte |
| 6 | `FW_VERSION_H` | U8 × 1 | R | Firmware version, high byte |
| 7 | `FW_VERSION_L` | U8 × 1 | R | Firmware version, low byte |
| 8 | `TIMESTAMP_SECOND` | U32 × 1 | R/W when unlocked | Current Harp seconds |
| 9 | `TIMESTAMP_MICRO` | U16 × 1 | R | Subsecond time in 32 µs units |
| 10 | `OPERATION_CTRL` | U8 × 1 | R/W | State, heartbeat, event, and alive controls |
| 11 | `RESET_DEV` | U8 × 1 | R/W command | Reset, save, defaults, and reported boot state |
| 12 | `DEVICE_NAME` | U8 × 25 | R/W | Zero-padded device name |
| 13 | `SERIAL_NUMBER` | U16 × 1 | R | Deprecated serial number derived from UID bytes 0–1 |
| 14 | `CLOCK_CONFIG` | U8 × 1 | R/W | Synchronization role/capability and lock controls |
| 15 | `TIMESTAMP_OFFSET` | U8 × 1 | R/W compatibility stub | Deprecated; writes force zero |
| 16 | `UID` | U8 × 16 | R | Device UID; default includes base MAC at bytes 8–13 |
| 17 | `TAG` | U8 × 8 | R | Zero-padded short tag |
| 18 | `HEARTBEAT` | U16 × 1 | R | Active and synchronized status bits |
| 19 | `VERSION` | U8 × 32 | R | Protocol, firmware, hardware, core ID, and reserved/hash bytes |

## Operation control bits
```mermaid
---
displayMode: compact
---
gantt
    title R_OPERATION_CTRL (010)
    dateFormat X
    axisFormat %

    section Bit
    7      :bit7, 0, 1
    6      :bit6, after bit7, 2
    5      :bit5, after bit6, 3
    4      :bit4, after bit5, 4
    3      :bit3, after bit4, 5
    2      :bit2, after bit3, 6
    1      :bit1, after bit2, 7
    0      :bit0, after bit1, 8

    section Id
    TS_ALIVE     :id7, 0, 1
    OP_LED       :id6, after id7, 2
    VISUAL_IND   :id5, after id6, 3
    MUTE         :id4, after bit5, 4
    DUMP         :id3, after id4, 5
    HB_EN        :id2, after bit3, 6
    MODE_1       :id1, after d2, 7
    MODE_0       :id0, after id1, 8

    section Default
    0      :d7, 0, 1
    0      :d6, after d7, 2
    0      :d5, after d6, 3
    0      :d4, after d5, 4
    0      :d3, after bit4, 5
    0      :d2, after id3, 6
    0      :d1, after d2, 7
    0      :d0, after id1, 8
```
| Bit(s) | Meaning |
| --- | --- |
| 0–1 | operation mode: 0 standby, 1 active, 2 reserved, 3 speed |
| 2 | heartbeat enable |
| 3 | dump enable |
| 4 | mute enable |
| 5 | visual indication enable |
| 6 | operation LED enable |
| 7 | timestamp-alive enable |

Speed mode writes are rejected by the current ESP32 implementation.

## Reset-device bits

```mermaid
---
displayMode: compact
---
gantt
    title R_RESET_DEV (011)
    dateFormat X
    axisFormat %

    section Bit
    7      :bit7, 0, 1
    6      :bit6, after bit7, 2
    5      :bit5, after bit6, 3
    4      :bit4, after bit5, 4
    3      :bit3, after bit4, 5
    2      :bit2, after bit3, 6
    1      :bit1, after bit2, 7
    0      :bit0, after bit1, 8

    section Id
    BOOT_SAVED   :id7, 0, 1
    BOOT_DEFAULT :id6, after id7, 2
    DFU_REQ      :id5, after d6, 3
    —            :id4, after bit5, 4
    ERASE_NAME   :id3, after id4, 5
    SAVE         :id2, after bit3, 6
    RESTART      :id1, after d2, 7
    ERASE        :id0, after id1, 8

    section Default
    0      :d7, 0, 1
    0      :d6, after d7, 2
    0      :d5, after d6, 3
    0      :d4, after bit5, 4
    0      :d3, after id4, 5
    0      :d2, after bit3, 6
    0      :d1, after d2, 7
    0      :d0, after id1, 8
```

| Bit | Meaning |
| ---: | --- |
| 0 | erase saved core data and restart |
| 1 | restart; saved values are restored during initialization |
| 2 | save eligible registers and restart |
| 3 | erase the saved device-name override and restart |
| 5 | DFU request; currently maps to a normal ESP restart |
| 6 | boot-default status/request bit; writes are currently rejected |
| 7 | boot-saved request bit; writes are currently rejected |

## Clock-config bits

```mermaid
---
displayMode: compact
---
gantt
    title R_CLOCK_CONFIG (014)
    dateFormat X
    axisFormat %

    section Bit
    7      :bit7, 0, 1
    6      :bit6, after bit7, 2
    5      :bit5, after bit6, 3
    4      :bit4, after bit5, 4
    3      :bit3, after bit4, 5
    2      :bit2, after bit3, 6
    1      :bit1, after bit2, 7
    0      :bit0, after bit1, 8

    section Id
    CLK_LOCK       :id7, 0, 1
    CLK_UNLOCK     :id6, after id7, 2
    —              :id5, after d6, 3
    GEN_ABLE       :id4, after bit5, 4
    REP_ABLE       :id3, after id4, 5
    —              :id2, after bit3, 6
    CLK_GEN        :id1, after d2, 7
    CLK_REP        :id0, after id1, 8

    section Default
    0      :d7, 0, 1
    0      :d6, after d7, 2
    0      :d5, after d6, 3
    0      :d4, after bit5, 4
    0      :d3, after id4, 5
    0      :d2, after bit3, 6
    0      :d1, after d2, 7
    0      :d0, after id1, 8
```

| Bit | Meaning |
| ---: | --- |
| 0 | repeater mode selected |
| 1 | generator mode selected |
| 3 | repeater capable |
| 4 | generator capable |
| 6 | unlock clock configuration |
| 7 | lock clock configuration |

## ESP32 network extension

| Address | Name | Type | Size | Access | Saved | Purpose |
| ---: | --- | --- | ---: | --- | --- | --- |
| 32 | `NET_SSID` | U8 | 32 bytes | R/W | yes | Wi-Fi SSID, NUL-terminated and zero-padded |
| 33 | `NET_PASSWORD` | U8 | 64 bytes | R/W | yes | Wi-Fi password; reads return zeroes |
| 34 | `NET_ENDPOINT` | U8 | 18 bytes | R/W | yes | 16 address bytes followed by little-endian TCP port |
| 35 | `NET_CONFIG` | U8 | 1 byte | R/W | yes | packed desired controls and live status |

`NET_ENDPOINT` accepts an IPv4 address in IPv4-mapped IPv6 form or a raw IPv6 address. Port bytes are `[low, high]`.

### `NET_CONFIG` encoding


```mermaid
---
displayMode: compact
---
gantt
    title R_NET_CONFIG (035)
    dateFormat X
    axisFormat %

    section Bit
    7      :bit7, 0, 1
    6      :bit6, after bit7, 2
    5      :bit5, after bit6, 3
    4      :bit4, after bit5, 4
    3      :bit3, after bit4, 5
    2      :bit2, after bit3, 6
    1      :bit1, after bit2, 7
    0      :bit0, after bit1, 8

    section Id
    CLEAR         :id7, 0, 1
    APPLY         :id6, after id7, 2
    STATUS_TCP    :id5, after id6, 3
    STATUS_IP     :id4, after id5, 4
    STATUS_WIFI   :id3, after id4, 5
    STATUS_VALID  :id2, after id3, 6
    ENABLE_TCP    :id1, after id2, 7
    ENABLE_WIFI   :id0, after id1, 8

    section Default
    0      :d7, 0, 1
    0      :d6, after d7, 2
    0      :d5, after d6, 3
    0      :d4, after d5, 4
    0      :d3, after d4, 5
    0      :d2, after d3, 6
    0      :d1, after d2, 7
    0      :d0, after d1, 8
```
| Bit | Mask | Direction | Meaning |
| ---: | ---: | --- | --- |
| 0 | `0x01` | host → device | Wi-Fi enabled |
| 1 | `0x02` | host → device | TCP connect/reconnect behavior enabled |
| 2 | `0x04` | device status | configuration valid |
| 3 | `0x08` | device status | Wi-Fi link up |
| 4 | `0x10` | device status | IP address acquired |
| 5 | `0x20` | device status | TCP connected |
| 6 | `0x40` | host command | apply configuration |
| 7 | `0x80` | host command | clear configuration |

Write `0x41` to enable/apply Wi-Fi, `0x43` to enable/apply Wi-Fi and TCP,
or `0x80` to erase the saved configuration and disconnect. Status bits written
by the host are ignored. Command bits 6–7 are actions rather than durable modes
and should not be set together. The password is cleared from the live register
buffer after application, but remains available to the network manager and may
be stored in NVS. See [Networking](networking.md) for the complete encoding and
read examples.
