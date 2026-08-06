# ESP32-CAM integration

This note covers the original ESP32 on AI-Thinker-style ESP32-CAM boards.

## Recommended channel allocation

| Function | Peripheral / pins | Notes |
| --- | --- | --- |
| Harp host | UART0, TX GPIO1, RX GPIO3 | Default 921600 baud; disable the ESP-IDF serial console |
| Sync receive | UART2 remapped to RX GPIO2 | Receiver-only configuration used by the pellet-dispenser app |
| Diagnostics | Bluetooth Classic SPP | Keeps log text away from binary Harp framing |
| Camera | Board-specific camera pins | Consumes many GPIOs and LEDC timer/channel resources |

UART2 is usable when remapped; its default pins conflict with flash on common ESP32 modules. The relevant constraint is pin routing, not the UART controller itself.

SD card must be disabled; when SD is active it consumes GPIO2/4/12/13/14/15, which are the only free GPIOs after camera and PSRAM are assigned.

## Console and boot behavior

UART0 carries ROM boot output before the application starts. After boot, disable the ESP-IDF console on UART0 so log messages cannot corrupt Harp frames. If diagnostics are required, the repository includes a non-blocking Bluetooth SPP log sink.

The example Bluetooth device name is `ESP32CAM-LOG`, with SPP service `ESP32CAM-SPP-LOG`. The logger uses a bounded ring buffer and drops output rather than blocking time-critical work when full.

BT logger is enabled when
```cpp
// Implement a custom log handler that writes to a lwip socket, then:
esp_log_set_vprintf(my_tcp_log_vprintf);
```


## Pin and peripheral conflicts

- GPIO2 is a boot strapping pin; ensure the sync source does not force an invalid boot level.
- Camera XCLK commonly uses LEDC timer 0/channel 0. Allocate servos on a different timer/channel.
- GPIO33 is commonly available for the on-board red indicator LED, active low on many boards.
- PSRAM availability and pin mapping vary across ESP32-CAM clones; validate the exact module.

## Synchronization caveat

The ESP32-CAM application example here receives sync on GPIO2 and has no sync TX pin, so it must advertise receiver-only behavior. Do not enable repeater or generator mode without a deliberate output pin and electrical design.

## Required `sdkconfig` / `menuconfig` settings

```
CONFIG_HARP_TRANSPORT_UART=y
CONFIG_HARP_UART_PORT=0
CONFIG_HARP_UART_TX_PIN=1
CONFIG_HARP_UART_RX_PIN=3
CONFIG_HARP_UART_BAUD=921600
CONFIG_ESP_CONSOLE_NONE=y
```