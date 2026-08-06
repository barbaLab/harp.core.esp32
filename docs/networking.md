# Networking

The network extension adds an optional Wi-Fi station and outbound TCP transport. The ESP32 connects to a host endpoint; it does not open a listening server.

## Network registers

All four registers use the Harp `U8` payload type and require the complete,
fixed-size payload on writes.

| Address | Register | Harp type | Payload size | Encoding |
| ---: | --- | --- | ---: | --- |
| 32 | `NET_SSID` | `U8` | 32 bytes | UTF-8/ASCII byte string, NUL-terminated and zero-padded |
| 33 | `NET_PASSWORD` | `U8` | 64 bytes | UTF-8/ASCII byte string, NUL-terminated and zero-padded; reads return 64 zero bytes |
| 34 | `NET_ENDPOINT` | `U8` | 18 bytes | 16-byte binary IP address followed by a 2-byte little-endian TCP port |
| 35 | `NET_CONFIG` | `U8` | 1 byte | packed enable, status, and command bits described below |

The firmware always forces the last byte of `NET_SSID` and `NET_PASSWORD` to
NUL, so their maximum usable text lengths are 31 and 63 bytes respectively.

## Configuration sequence

1. Write `NET_SSID` (address 32, `U8`, 32 bytes).
2. Write `NET_PASSWORD` (address 33, `U8`, 64 bytes).
3. Write `NET_ENDPOINT` (address 34, `U8`, 18 bytes).
4. Write `NET_CONFIG` (address 35, `U8`, 1 byte) with the required enable bits and the `APPLY` bit.
5. Read `NET_CONFIG` until the desired status bits are set.

The current validity check requires a non-empty SSID and a syntactically valid IP address. It does not reject port zero. Host software should validate the port before applying a configuration.

## `NET_ENDPOINT` encoding

`NET_ENDPOINT` contains 18 bytes:

| Offset | Length | Field |
| ---: | ---: | --- |
| 0 | 16 | IPv6 address, or IPv4-mapped IPv6 address |
| 16 | 2 | TCP port, unsigned little-endian |

For IPv4 `192.0.2.10`, encode `::ffff:192.0.2.10` in the first 16 bytes.

## `NET_CONFIG` encoding

`NET_CONFIG` is one unsigned byte. The host controls bits 0, 1, 6, and 7;
bits 2–5 report live device status.

| Bit | Mask | Name | Direction | Meaning when set |
| ---: | ---: | --- | --- | --- |
| 0 | `0x01` | `ENABLE_WIFI` | host → device | enable Wi-Fi station mode |
| 1 | `0x02` | `ENABLE_TCP` | host → device | enable the outbound TCP client |
| 2 | `0x04` | `STATUS_CFG_VALID` | device → host | SSID is non-empty and the IP encoding is valid |
| 3 | `0x08` | `STATUS_WIFI_UP` | device → host | Wi-Fi link is up |
| 4 | `0x10` | `STATUS_IP_OK` | device → host | the station has acquired an IP address |
| 5 | `0x20` | `STATUS_TCP_CONN` | device → host | TCP is connected to the configured endpoint |
| 6 | `0x40` | `APPLY` | host command | save the register values and apply/connect |
| 7 | `0x80` | `CLEAR` | host command | erase the saved network configuration and disconnect |

Build a host write as:

```text
value = ENABLE_WIFI | ENABLE_TCP | command
```

Set only the enables that are wanted. Status bits supplied by the host are
ignored, and command bits are actions rather than persistent state. Do not set
`APPLY` and `CLEAR` in the same write.

Common values are:

| Value | Host request |
| ---: | --- |
| `0x40` | apply with both Wi-Fi and TCP disabled |
| `0x41` | enable Wi-Fi and apply |
| `0x43` | enable Wi-Fi and TCP, then apply |
| `0x80` | clear saved configuration and disconnect |

On reads, bits 0–1 show the retained enable state and bits 2–5 show current
status. For example, `0x1D` means Wi-Fi is enabled, the configuration is valid,
the Wi-Fi link is up, and an IP address has been acquired; `0x3F` means Wi-Fi
and TCP are enabled and every status flag is set.

## Runtime behavior

- Wi-Fi uses station mode and disables Wi-Fi power saving for lower latency.
- Authentication is configured with a WPA2-PSK threshold.
- TCP sets `TCP_NODELAY`.
- Failed connections retry with exponential delay from 500 ms up to 8 s.
- Incoming TCP and serial/USB messages use separate parsers.
- Replies return through the request transport.
- Spontaneous events are broadcast to every connected transport.

The transmit path can batch data up to 4096 bytes or approximately 500 µs. Core reply paths may request an immediate flush, so batching primarily benefits event bursts.

## Persistence

The four network registers are saved in NVS with other eligible core registers. On boot, a saved configuration with the Wi-Fi enable bit set is applied automatically.

The implementation uses namespace `harp_regs` and address-derived keys such as `reg_32`. Older source comments that refer to a separate `harp_net/cfg_v1` snapshot do not describe the current storage path.

## Security

The TCP stream is unencrypted and unauthenticated. Anyone who can reach or impersonate the configured endpoint can exchange Harp frames. Use a trusted, isolated network or an authenticated encrypted tunnel.

Password reads are masked and the register payload is cleared after applying it. These measures do not encrypt credentials in NVS. Enable ESP-IDF NVS encryption and secure boot/flash encryption where the deployment requires credential protection.

## Operational caveats

- The network task owns link and socket lifecycle; application code should not manipulate its socket directly.
- Clearing configuration tears down the network. Re-applying within the same boot should be regression-tested because the current disconnect path deletes the batching timer.
- Reconnect delay has no jitter, so many devices starting together may retry in lockstep.
- TCP should not be exposed to untrusted input until frame checksum and header validation are enforced.
