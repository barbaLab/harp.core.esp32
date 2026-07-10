# Harp Synchronization Clock — ESP32 Implementation

## 1. Overview

This document describes the ESP32 implementation of the Harp Synchronization Clock protocol used in `barbaLab/harp.core.esp32`, covering both the **receiver** (client) and **transmitter** (generator/repeater) roles. It reflects the design as implemented in `HarpSynchronizer` and its integration with `HarpCore`.

The Harp Synchronization Clock is a dedicated serial bus that disseminates the current whole-second time across Harp devices, allowing every device on the bus to align its local clock to a shared reference with sub-millisecond precision.

## 2. Protocol Summary

The protocol is defined by the Harp Synchronization Clock specification (harp-tech/protocol). Key facts:

- Transport: dedicated RS-232-style serial line at **100 kbps**, 8N1.
- Frame size: **6 bytes** per packet.
- Frame layout:
  - Byte 0: `0xAA`
  - Byte 1: `0xAF`
  - Bytes 2–5: `U32`, little-endian, encoding the *current* whole second.
- Timing constraint: the **last byte** of the frame must **begin** transmission exactly **672 microseconds before** the end of the current second.
- Physical layer: typically a simple 3.5 mm audio-style cable (Switchcraft 35RASMT2BHNTRX), isolated from the main Harp data bus.

Because the last byte's start time is fixed relative to the second boundary, a receiver that captures the arrival time of that last byte can reconstruct the exact second boundary without needing the full packet's transmission time to be jitter-free: only the *last byte's start edge* matters.

## 3. Architecture

### 3.1 Roles

`HarpSynchronizer` can operate in up to three roles simultaneously, gated by capability bits (`REP_ABLE`, `GEN_ABLE`) and runtime mode bits (`CLK_REP`, `CLK_GEN`) in `R_CLOCK_CONFIG`:

| Role | Trigger | Behavior |
|---|---|---|
| Receiver | Always active | Decodes incoming frames, disciplines local clock offset |
| Generator | `CLK_GEN` set, `GEN_ABLE` capable | Emits sync frames every second from its own clock |
| Repeater | `CLK_REP` set, `REP_ABLE` capable | Re-emits a validated incoming frame downstream, re-timed to the local (now-synced) clock |

A device can be receiver+repeater (bus relay) or receiver+generator (master clock), depending on board wiring and compile-time capability bits set in `app/main`.

### 3.2 Register ownership

`HarpCore::regs` (the `RegValues` struct) is the **single source of truth** for all Harp registers, including the four clock-related ones:

- `R_TIMESTAMP_SECOND`
- `R_TIMESTAMP_MICRO`
- `R_CLOCK_CONFIG`
- `R_TIMESTAMP_OFFSET` (now deprecated)

`HarpSynchronizer` reads and writes these directly through small static accessors exposed by `HarpCore`:

```cpp
HarpCore::clock_config_reg()
HarpCore::set_clock_config_reg(uint8_t)
HarpCore::set_timestamp_second_raw(uint32_t)
HarpCore::set_timestamp_micro_raw(uint16_t)
// timestamp_offset register was deprecated in the last iteration. 
// Core does not offer accessor anymore.
// HarpCore::timestamp_offset_reg() deprecated
// HarpCore::set_timestamp_offset_reg(uint8_t) deprecated
```

`R_TIMESTAMP_SECOND` and `R_TIMESTAMP_MICRO` are live-computed values (derived from `esp_timer_get_time()` plus the synchronizer's offset), so they are pushed into `HarpCore::regs` on demand via `HarpSynchronizer::refresh_timestamp_registers()`, called by `HarpCore` immediately before replying to a read of either register.

## 4. Receiver Design

### 4.1 State machine

The receiver decodes incoming frames with a simple byte-oriented state machine driven from the UART RX interrupt:

```
WAIT_HEADER_0 -> WAIT_HEADER_1 -> WAIT_SEC_0 -> WAIT_SEC_1 -> WAIT_SEC_2 -> WAIT_SEC_3 -> FRAME_COMPLETE
```

- Byte 0 must be `0xAA`, else stay in `WAIT_HEADER_0`.
- Byte 1 must be `0xAF`, else reset to `WAIT_HEADER_0`.
- Bytes 2–5 are captured into `sync_data_[0..3]` (little-endian `U32`).
- On the 6th byte, the frame is considered complete and decoding proceeds.

### 4.2 Dual-path timing capture

Software-only UART byte reception has enough scheduling jitter (buffering, ISR latency) that relying purely on "time of last UART byte read" would degrade precision. To improve this, the sync input GPIO is routed to multiple paths via the ESP32 GPIO matrix:

1. **UART RX** decodes byte content (header validation, second value).
2. **GPIO interrupt** captures the absolute timestamp of the first relevant frame edge.
3. **RMT RX** measures relative edge-to-edge durations across the waveform and optionally refines/validates total frame duration.

When hardware timestamping is enabled (`Config::hw_timestamp_enabled`):
- A GPIO edge ISR (`gpio_sync_edge_isr`) captures `frame_start_system_us_` at the first falling edge while in `WAIT_HEADER_0`.
- The RMT peripheral captures the full symbol stream and computes `rmt_frame_duration_us_` in `rmt_rx_done_callback`.
- The frame's measured duration is validated against the expected ~600 µs (6 bytes × 100 µs at 100 kbps) within a tolerance window (`HARP_SYNC_RMT_FRAME_TOL_US`).
- The final-byte arrival time is reconstructed as `frame_start_system_us_ + measured_duration_us`, rather than relying on the UART ISR's own timestamp.

If hardware timestamping is disabled or unavailable, the receiver falls back to using the UART byte-read time directly, with the nominal `HARP_SYNC_PACKET_US` (600 µs) duration assumed.

### 4.3 Second reconstruction

On a complete, validated frame:

```
target_harp_us = (encoded_sec + 1) * 1_000_000 - 672
offset_us_64   = recv_end_system_us - target_harp_us
```

This offset is then used by `system_to_harp_us_64()` / `harp_to_system_us_64()` for all subsequent time conversions.

### 4.4 Sequential frame validation

Successive frames are expected to encode consecutive seconds. If a received `encoded_sec` does not equal `last_encoded_sec_ + 1`, the receiver marks itself unsynced (`has_synced_ = false`) and does not apply the new offset that cycle, but keeps tracking the new value to detect stability going forward. This avoids applying a single corrupted or out-of-order frame to the live clock.

### 4.5 Lock behavior

If `R_CLOCK_CONFIG.CLK_LOCK` is set, incoming frames are still decoded (to keep the state machine in sync) but their effect is discarded: no offset update occurs, matching the required "reject new timestamp writes and preserve the current synchronized value" behavior. The device defaults to unlocked after boot.

## 5. Transmitter Design (Generator & Repeater)

### 5.1 Goals

The transmit path must start the **last byte** of the 6-byte frame exactly 672 µs before the second boundary, with minimal dependence on FreeRTOS task scheduling. The implementation uses:

- A **hardware timer** (`esp_timer`) with **ISR dispatch** (`ESP_TIMER_ISR`) to schedule the moment the frame should begin transmission.
- A **single burst write into the UART TX FIFO** (via `uart_ll_write_txfifo`, the same low-level HAL call the UART driver itself uses) so that, once triggered, the remaining bytes are paced entirely by UART hardware at the fixed 100 kbps rate with no further CPU/ISR involvement needed to hit the 672 µs target on the last byte.

### 5.2 Scheduling math

Given a target second `S`:

```
last_byte_target_harp_us   = (S + 1) * 1_000_000 - 672
last_byte_target_system_us = harp_to_system_us_64(last_byte_target_harp_us)
byte0_target_system_us     = last_byte_target_system_us - (5 bytes * 100 us)   // 500 us lead
delay_us                   = byte0_target_system_us - now_us
esp_timer_start_once(tx_timer_, delay_us)
```

Because all 6 bytes are pushed into the FIFO in one write when the timer fires, and the baud rate is fixed, byte 5 (the last byte) begins exactly 500 µs after byte 0 begins, which is exactly the 672 µs-before-boundary target, given byte 0 was scheduled 500 µs ahead of that.

### 5.3 Generator mode

Enabled when `R_CLOCK_CONFIG.CLK_GEN` is set and the board is compile-time `GEN_ABLE`:

- On enabling, the next whole second is computed and a one-shot timer is armed for that second's frame.
- After each transmission, the ISR (`tx_dispatch_isr_`) immediately re-arms the timer for the following second, producing a self-sustaining periodic stream with no task-level involvement.
- Disabling `CLK_GEN` stops the timer on the next register write.

### 5.4 Repeater mode

Enabled when `R_CLOCK_CONFIG.CLK_REP` is set and the board is compile-time `REP_ABLE`:

- On each successfully validated incoming frame (passing header, sequencing, and lock checks), the receiver path calls the same scheduling routine used by the generator, targeting `encoded_sec + 1`.
- The retransmitted frame is timed against the *repeater's own, now-resynchronized* clock rather than being blindly forwarded byte-for-byte, so timing accuracy is not degraded by upstream jitter accumulated over multiple hops.

### 5.5 Concurrency notes

- All timing-critical work (GPIO edge capture, RMT capture, UART FIFO writes, TX scheduling) happens in ISR context or hardware peripherals.
- No FreeRTOS task, queue, or polling loop is on the critical timing path for either RX or TX.
- Register updates visible to the rest of the firmware (`HarpCore::regs`) are plain volatile writes; there is no cross-task locking, consistent with the existing core's approach to register access.

## 6. Register Reference

| Register | Address | Type | Owner (storage) | Notes |
|---|---|---|---|---|
| `R_TIMESTAMP_SECOND` | 8 | U32 | `HarpCore::regs` | Refreshed from synchronizer before reply |
| `R_TIMESTAMP_MICRO` | 9 | U16 | `HarpCore::regs` | 32 µs per LSB; refreshed before reply |
| `R_CLOCK_CONFIG` | 14 | U8 | `HarpCore::regs` | Written via `HarpSynchronizer::set_clock_config_reg()` |
| `R_TIMESTAMP_OFFSET` | 15 | U8 | `HarpCore::regs` |deprecated |

### `R_CLOCK_CONFIG` bit layout

| Bit | Name | Meaning |
|---|---|---|
| 0 | `CLK_REP` | Repeat incoming sync clock to output |
| 1 | `CLK_GEN` | Generate sync clock to output |
| 3 | `REP_ABLE` | Repeater capability (read-mostly, board-defined) |
| 4 | `GEN_ABLE` | Generator capability (read-mostly, board-defined) |
| 6 | `CLK_UNLOCK` | Permit writes to timestamp registers |
| 7 | `CLK_LOCK` | Reject writes to timestamp registers |

Writes are sanitized by `HarpSynchronizer::sanitize_clock_config_()`: `CLK_REP`/`CLK_GEN` are masked against the board's actual capability bits, and lock state resolves from whichever of `CLK_LOCK`/`CLK_UNLOCK` is set in the request (falling back to the previous lock state if neither is set).

<!-- ## 7. Validation Checklist

- [ ] Logic analyzer capture confirms transmitted frame format (`0xAA 0xAF` + little-endian `U32` second).
- [ ] Last-byte start time measured at 672 µs ± a few µs before the second boundary, across multiple seconds.
- [ ] Receiver reconstructs second boundary with repeatable sub-millisecond error against a reference generator.
- [ ] Header corruption (bad byte 0/1) triggers clean resynchronization without hanging the state machine.
- [ ] Sequential-frame check correctly flags `has_synced_ = false` on a dropped or corrupted frame, and recovers on the next valid consecutive pair.
- [ ] `CLK_LOCK` prevents both incoming-frame-driven and manual `R_TIMESTAMP_SECOND` writes from changing the clock offset.
- [ ] Generator mode free-runs correctly across minute/hour rollovers.
- [ ] Repeater mode re-times output frames against its own synced clock, not a naive pass-through of received bytes. -->
