# Harp synchronization on ESP32

The Harp synchronization clock distributes a whole-second time reference on a
dedicated serial link. Each device combines that reference with its local
microsecond timer, allowing messages and register reads to use the same Harp
time without carrying a continuous clock signal.

`HarpSynchronizer` supports three roles:

- **receiver** — decodes an upstream clock and aligns the local Harp time;
- **repeater** — receives a valid clock frame and regenerates it downstream;
- **generator** — produces the master clock.

Reception is always enabled. Repeater and generator modes are available only
when the board advertises the corresponding capability in `CLOCK_CONFIG`.

## Wire format and timing model

The synchronization link uses a dedicated UART at 100 kbit/s, 8-N-1. One frame
is sent per second:

| Byte | Value | Meaning |
| ---: | --- | --- |
| 0 | `0xAA` | Header byte 0 |
| 1 | `0xAF` | Header byte 1 |
| 2–5 | little-endian `U32` | Encoded whole second, `S` |

Each UART byte contains one start bit, eight data bits, and one stop bit, so a
byte occupies 100 µs and the complete frame occupies 600 µs. The last byte must
**start 672 µs before the end of encoded second `S`**. Its target time is:

```text
last_byte_harp_us = (S + 1) * 1,000,000 - 672
```

Only the start time of the last byte is tied to the second boundary. The
receiver can therefore recover the boundary from the frame timing even when
software does not service every received byte at a deterministic instant.

## Local Harp time

ESP-IDF's 64-bit microsecond timer, `esp_timer_get_time()`, is the local time
base. Synchronization maintains an offset between that timer and Harp time:

```text
harp_time_us   = system_time_us - offset_us
system_time_us = harp_time_us + offset_us
```

The live time is exposed through the standard core registers:

| Address | Register | Type | Size | Value |
| ---: | --- | --- | ---: | --- |
| 8 | `TIMESTAMP_SECOND` | `U32` | 4 bytes | Whole seconds |
| 9 | `TIMESTAMP_MICRO` | `U16` | 2 bytes | 32 µs units (0–31,249) |
| 14 | `CLOCK_CONFIG` | `U8` | 1 byte | Modes, capabilities, and lock |
| 15 | `TIMESTAMP_OFFSET` | `U8` | 1 byte | Deprecated; always zero |

`TIMESTAMP_SECOND` and `TIMESTAMP_MICRO` are refreshed from the live clock
before a register reply. The same Harp time source is used when the core adds a
timestamp to an event message.

Writing `TIMESTAMP_SECOND` while the clock is unlocked changes the whole-second
component but preserves the current subsecond component. A manual write clears
the synchronized state until a valid external clock frame is accepted.

## Receiver operation

The receive path separates frame decoding from edge timing:

1. the UART driver receives the bytes;
2. `HarpSynchronizer::poll()`, called by `HarpCore::run()`, parses
   `0xAA 0xAF` followed by the four second bytes;
3. when hardware timestamping is enabled, a GPIO falling-edge ISR records the
   first frame edge and RMT measures the frame duration;
4. the decoded second and measured arrival time update the clock offset.

RMT runs at 1 MHz. A measured frame duration from 480 to 720 µs is accepted
(the nominal 600 µs duration with a ±120 µs tolerance). If no valid RMT
duration is ready, the implementation uses the nominal 600 µs duration. If
hardware timestamping is disabled, it falls back to the time at which the
completed UART frame is processed, which has more software-dependent jitter.

For an accepted frame, the receiver computes:

```text
target_harp_us = (encoded_second + 1) * 1,000,000 - 672
offset_us      = measured_arrival_system_us - target_harp_us
```

### Sequence checks and recovery

After the first accepted frame, encoded seconds must increase by one. A
duplicate, skipped, corrupted, or out-of-order value is not applied: the device
clears its synchronized state and records that value as the new sequence
baseline. If the following frame is consecutive, it is accepted and
synchronization is restored.

Malformed headers reset the byte parser to the first-header state. A frame
received while the clock is locked is discarded without changing either the
offset or the saved sequence value. Consequently, after a sufficiently long
locked interval, the first frame received after unlocking establishes a new
sequence baseline and the following consecutive frame restores synchronization.

## Generator and repeater operation

Both transmit modes use the same timing path. An ISR-dispatched `esp_timer`
starts the frame, and all six bytes are written to the UART FIFO in one burst.
UART hardware then spaces the bytes at the configured baud rate, keeping task
scheduling out of the byte-to-byte timing path.

To make byte 5 start at the required instant, byte 0 is scheduled 500 µs
earlier:

```text
last_byte_harp_us   = (S + 1) * 1,000,000 - 672
last_byte_system_us = harp_to_system_us(last_byte_harp_us)
byte_0_system_us    = last_byte_system_us - 500
```

If the timer cannot be armed before that launch time, the implementation skips
the late frame rather than transmit a mistimed one, then targets the next
second.

In **generator mode**, the first frame is armed for the next whole second. Each
timer callback transmits the prepared frame and immediately arms the following
one.

In **repeater mode**, every accepted incoming frame is re-emitted through the
same scheduler. The output is timed against the repeater's newly aligned local
clock; it is not a byte-for-byte pass-through of the input stream.

## `CLOCK_CONFIG` encoding

| Bit | Mask | Name | Meaning |
| ---: | ---: | --- | --- |
| 0 | `0x01` | `CLK_REP` | Enable repeater mode |
| 1 | `0x02` | `CLK_GEN` | Enable generator mode |
| 2 | `0x04` | — | Reserved |
| 3 | `0x08` | `REP_ABLE` | Board is capable of repeating the clock |
| 4 | `0x10` | `GEN_ABLE` | Board is capable of generating the clock |
| 5 | `0x20` | — | Reserved |
| 6 | `0x40` | `CLK_UNLOCK` | Permit time updates |
| 7 | `0x80` | `CLK_LOCK` | Reject timestamp writes and received clock updates |

The core sanitizes writes before storing them:

- `CLK_REP` and `CLK_GEN` are retained only if the board advertises the
  corresponding capability;
- `REP_ABLE` and `GEN_ABLE` come from the board configuration, not from the
  host's write;
- if both lock bits are requested, `CLK_LOCK` wins;
- if neither lock bit is requested, the previous lock state is preserved.

## Board configuration

Initialize the synchronizer after `HarpCore::init()` and register it with the
core:

```cpp
HarpSynchronizer::Config sync_cfg = {};
sync_cfg.uart_id = UART_NUM_1;
sync_cfg.sync_rx_gpio = GPIO_NUM_18;
sync_cfg.sync_tx_gpio = GPIO_NUM_17;
sync_cfg.hw_timestamp_enabled = true;
sync_cfg.capability_bits =
    CLOCK_CFG_REP_ABLE_MASK | CLOCK_CFG_GEN_ABLE_MASK;
sync_cfg.default_mode_bits = CLOCK_CFG_CLK_GEN_MASK;

auto& sync = HarpSynchronizer::init(sync_cfg);
HarpCore::set_synchronizer(&sync);
```

Set `capability_bits` to zero for a receiver-only board. Only configure and
connect TX when the device can drive the synchronization bus. `default_mode_bits`
may contain `CLK_REP`, `CLK_GEN`, or neither; unsupported mode bits are removed
during initialization.

Avoid assigning the selected UART or GPIOs to another driver. Confirm voltage
levels, ground reference, direction, fan-out, and connector pinout for the
actual hardware; `HarpSynchronizer` does not provide electrical protection.

## Validation guidance

Validate timing on every supported board and ESP-IDF release:

1. record target, commit, SDK version, clock role, pins, and build configuration;
2. verify `0xAA 0xAF` and the little-endian seconds value on a logic analyzer;
3. compare the last-byte start edge with the represented second boundary;
4. measure worst-case timing over many cycles, including Wi-Fi, TCP, and
   application load;
5. test recovery after malformed, duplicate, skipped, and out-of-order frames;
6. verify that lock mode preserves the existing clock offset and rejects manual
   timestamp writes;
7. verify that a late generator or repeater frame is skipped, not emitted with
   invalid timing.

The companion `harp.core.esp32.tests` repository contains characterization
firmware and oscilloscope captures. Existing captures should be treated as
exploratory evidence until their instrument setup and firmware commit are
recorded.
