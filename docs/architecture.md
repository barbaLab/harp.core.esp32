# Architecture and runtime behavior

## Main components

| Component | Responsibility |
| --- | --- |
| `HarpCore` | Singleton lifecycle, transport polling, common register dispatch, state, heartbeat, and event routing |
| `HarpCApp` | C-compatible application register table and read/write/reset/state callbacks |
| `HarpSynchronizer` | Harp clock reception, repetition, generation, and hardware timestamping |
| `NetworkManager` | Wi-Fi station lifecycle, outbound TCP connection, retry, receive, and buffered transmit |
| `NvsRegStorage` | Persistence of eligible core/network register payloads |
| USB/UART backend | Host framing input and output selected at build time |

## Execution model

`HarpCore::run()` is non-blocking under normal operation and should be called repeatedly from a FreeRTOS task. Each iteration:

1. services synchronization;
2. updates state, heartbeat, and application state callbacks;
3. refreshes network status flags;
4. parses pending TCP bytes;
5. parses pending serial or USB bytes.

The application decides task affinity and priority. The example applications place Harp processing on one core and application work on the other. Avoid long blocking operations in application callbacks: message processing and heartbeat delivery share the Harp task.

## Message sources and destinations

Serial/USB and TCP have independent receive buffers. During request dispatch, the core records the input source. The reply is routed only to that source. A message sent outside a request context (such as a heartbeat or application event) is broadcast to all connected outputs.

This distinction matters when two hosts are connected: a USB configuration request will not be echoed to the TCP peer, but both peers can receive subsequent state events.

## Register configuration bit maps

Several registers have broken-out bit definitions that affect runtime behavior. The following sections document their layout with bitwise visualizations and direction annotations (host → device for writes, device status for reads) as well as some implementation notes.

### OPERATION_CTRL (address 0x10)

Controls operation mode, heartbeat enable, dump/mute modes, visual indication, operation LED, and timestamp-alive signaling. The core validates payload size before invoking any write handler.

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

| Bit | ID | Mask | Direction | Meaning |
| ---: | --- | ---: | --- | --- |
| 0–1 | MODE_1/0 | `0x03` | host → device | operation mode (0 standby, 1 active, 2 reserved, 3 speed) |
| 2 | HB_EN | `0x04` | host → device | heartbeat enable |
| 3 | DUMP | `0x08` | host → device | dump enable |
| 4 | MUTE | `0x10` | host → device | mute enable |
| 5 | VISUAL_IND | `0x20` | host → device | visual indication enable |
| 6 | OP_LED | `0x40` | host → device | operation LED enable |
| 7 | TS_ALIVE | `0x80` | host → device | timestamp-alive enable |

Speed mode (bit pattern `3`) is rejected by the current ESP32 implementation. The heartbeat register reports an active bit and a synchronized-clock bit; depending on these operation-control bits, the component emits heartbeat or timestamp-alive messages.

### RESET_DEV (address 0x11)

Command register for device reset operations. Writes are self-clearing after the core processes them.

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
    BOOT_DEF     :id6, after id7, 2
    DFU_REQ      :id5, after id6, 3
    —            :id4, after id5, 4
    ERASE_NAME   :id3, after id4, 5
    SAVE         :id2, after id3, 6
    RESTART      :id1, after id2, 7
    ERASE        :id0, after id1, 8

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

| Bit | ID | Mask | Direction | Meaning |
| ---: | ---: | ---: | --- | --- |
| 0 | ERASE | `0x01` | host → device | erase saved core data and restart |
| 1 | RESTART | `0x02` | host → device | restart; saved values are restored during initialization |
| 2 | SAVE | `0x04` | host → device | save eligible registers and restart |
| 3 | ERASE_NAME | `0x08` | host → device | erase the saved device-name override and restart |
| 5 | DFU_REQ | `0x20` | host → device | DFU request; currently maps to a normal ESP restart |
| 6 | BOOT_DEF | `0x40` | device status | boot-default status/request bit (writes rejected) |
| 7 | BOOT_SAVED | `0x80` | device status | boot-saved status/request bit (writes rejected) |

Bits 6–7 are read-only status indicators in the current implementation; host writes to them are ignored.

### CLOCK_CONFIG (address 0x14)

Controls clock synchronization role, capability advertisement, and lock state. The core sanitizes writes before storing: mode bits are retained only if the board advertises the corresponding capability; lock bits follow a precedence rule where `CLK_LOCK` wins over `CLK_UNLOCK`.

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

| Bit | ID | Mask | Direction | Meaning |
| ---: | ---: | ---: | --- | --- |
| 0 | CLK_REP | `0x01` | host → device | repeater mode selected |
| 1 | CLK_GEN | `0x02` | host → device | generator mode selected |
| 3 | REP_ABLE | `0x08` | device status | repeater capable (board-configured) |
| 4 | GEN_ABLE | `0x10` | device status | generator capable (board-configured) |
| 6 | CLK_UNLOCK | `0x40` | host command | unlock clock configuration |
| 7 | CLK_LOCK | `0x80` | host command | lock clock configuration |

When both lock bits are requested, `CLK_LOCK` wins. When neither is set, the previous lock state is preserved.

### NET_CONFIG (address 0x23 / 35)

Packed controls for Wi-Fi and TCP connectivity. Command bits 6–7 are actions rather than durable modes and should not be set together. Status bits written by the host are ignored.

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
    CLEAR        :id7, 0, 1
    APPLY        :id6, after id7, 2
    STATUS_TCP   :id5, after id6, 3
    STATUS_IP    :id4, after bit5, 4
    STATUS_WIFI  :id3, after id4, 5
    STATUS_VALID :id2, after bit3, 6
    ENABLE_TCP   :id1, after d2, 7
    ENABLE_WIFI  :id0, after id1, 8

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

| Bit | ID | Mask | Direction | Meaning |
| ---: | ---: | ---: | --- | --- |
| 0 | ENABLE_WIFI | `0x01` | host → device | Wi-Fi enabled |
| 1 | ENABLE_TCP | `0x02` | host → device | TCP connect/reconnect behavior enabled |
| 2 | STATUS_VALID | `0x04` | device status | configuration valid |
| 3 | STATUS_WIFI | `0x08` | device status | Wi-Fi link up |
| 4 | STATUS_IP | `0x10` | device status | IP address acquired |
| 5 | STATUS_TCP | `0x20` | device status | TCP connected |
| 6 | APPLY | `0x40` | host command | apply configuration |
| 7 | CLEAR | `0x80` | host command | clear configuration |

Write `0x41` to enable/apply Wi-Fi, `0x43` to enable/apply Wi-Fi and TCP, or `0x80` to erase the saved configuration and disconnect. The password is cleared from the live register buffer after application but remains available to the network manager.

## Connection-driven state

The core recognizes `Standby` and `Active` as normal runtime states. A host connection automatically promotes `Standby` to `Active`. After the final host disconnects, a three-second grace interval precedes the transition back to `Standby`.

| State | Default heartbeat interval | Application events |
| --- | ---: | --- |
| Active | 1 s | enabled |
| Standby | 3 s | suppressed |

The heartbeat register reports an active bit and a synchronized-clock bit. Depending on operation-control bits, the component emits heartbeat or timestamp-alive messages.

On the UART backend, successful UART-driver installation is currently treated as a connected host because UART has no link-state handshake. Applications that require a true session indication should explicitly manage Harp state or add a higher-level handshake.

## Identity and versions

The default 16-byte UID is mostly zero-filled, with the six-byte ESP32 base MAC copied to bytes 8–13. Applications can override the UID before initialization.

### `UID` (address 0x10) — 16 x U8

```mermaid
---
displayMode: compact
---
gantt
    title R_UID (bytes 0–15)
    dateFormat X
    axisFormat %
    tickInterval 0

    section Byte
    15 :byte15, 0, 1
    14 :byte14, after byte15, 2
    13 :byte13, after byte14, 3
    12 :byte12, after byte13, 4
    11 :byte11, after byte12, 5
    10 :byte10, after byte11, 6
    9  :byte9,  after byte10, 7
    8  :byte8,  after byte9, 8
    7  :byte7,  after byte8, 9
    6  :byte6,  after byte7, 10
    5  :byte5,  after byte6, 11
    4  :byte4,  after byte5, 12
    3  :byte3,  after byte4, 13
    2  :byte2,  after byte3, 14
    1  :byte1,  after byte2, 15
    0  :byte0,  after byte1, 16

    section Id
    RESERVED         :id_reserved, 0, 2
    BASE_MAC[5-0]    :id_mac, after id_reserved, 8
    APP_DEFINED[7-0] :id_app, after id_mac, 16

    section Default
    0          :d_reserved, 0, 2
    eFuse MAC  :d_mac, after d_reserved, 8
    0          :d_app, after d_mac, 16
```

| Byte | Meaning |
| ---: | --- |
| 0–7 | Application-defined; default zero |
| 8–13 | ESP32 base MAC address (bytes 0–5 of the MAC) |
| 14–15 | Reserved; currently zero |

### `VERSION` (address 0x13) — 32 × U8
The version register contains:

```mermaid
---
displayMode: compact
---
gantt
    title R_VERSION (bytes 0–31)
    dateFormat X
    axisFormat %

    section Byte
    31     :byte31, 0, 1
    30     :byte30, after byte31, 2
    ...    :byte29, after byte30, 3
    12     :byte12, after byte13, 4
    11     :byte11, after byte12, 5
    10     :byte10, after byte11, 6
    9      :byte9, after byte10, 7
    8      :byte8, after byte9, 8
    7      :byte7, after byte8, 9
    6      :byte6, after byte7, 10
    5      :byte5, after byte6, 11
    4      :byte4, after byte5, 12
    3      :byte3, after byte4, 13
    2      :byte2, after byte3, 14
    1      :byte1, after byte2, 15
    0      :byte0, after byte1, 16

    section Id
    INTERFACE_HASH :id31, 0, 4
    CORE_ID_3      :id11, after id31, 5
    CORE_ID_2      :id10, after id11, 6
    CORE_ID_1      :id9, after id10, 7
    HW_PATCH       :id8, after id9, 8
    HW_MINOR       :id7, after id8, 9
    HW_MAJOR       :id6, after id7, 10
    FW_PATCH       :id5, after id6, 11
    FW_MINOR       :id4, after id5, 12
    FW_MAJOR       :id3, after id4, 13
    PROT_PATCH    :id2, after id3, 14
    PROT_MINOR    :id1, after id2, 15
    PROT_MAJOR   :id0, after id1, 16

    section Default
    0      :d31, 0, 1
    0      :d30, after d31, 2
    0      :d29, after d30, 3
    0      :d12, after d29, 4
    —      :d11, after d12, 5
    —      :d10, after d11, 6
    —      :d9, after d10, 7
    —      :d8, after d9, 8
    —      :d7, after d8, 9
    —      :d6, after d7, 10
    —      :d5, after d6, 11
    —      :d4, after d5, 12
    —      :d3, after d4, 13
    —      :d2, after d3, 14
    —      :d1, after d2, 15
    —      :d0, after d1, 16
```

| Bytes | Meaning |
| ---: | --- |
| 0–2 | Harp protocol major, minor, patch |
| 3–5 | Application firmware major, minor, patch |
| 6–8 | Hardware major, minor, patch |
| 9–11 | Core identifier (`E`, `3`, `2`) |
| 12–31 | Reserved/hash bytes; currently zero |

## Persistence boundary

Successful writes to eligible non-volatile core or network registers are saved in NVS under namespace `harp_regs`, using one key per register address. Values are restored during initialization.

Application registers are not included in this storage path yet, even when their descriptors mark them non-volatile. Applications must provide their own persistence until the core is extended to save app registers.

## Framing robustness

Serial and TCP parsers accumulate complete Harp frames across arbitrary transport chunks. The current dispatcher does not verify incoming checksums and does not call the available invalid-header resynchronization helper. This should be corrected before exposing a device to untrusted or noisy transports.
