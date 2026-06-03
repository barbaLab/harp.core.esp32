# ESP32-CAM (AI-Thinker) Configuration Guide

## Hardware constraints

- **Chip**: ESP32 (Xtensa LX6 dual-core)
- **No native USB OTG** - transport backend must be `HARP_TRANSPORT_UART`
- **SD card must be disabled** - when SD is active it consumes GPIO2/4/12/13/14/15;
  those are the only free GPIOs after camera and PSRAM are assigned.
- **UART2 is unusable** - GPIO16 is the PSRAM chip-select; reassigning it crashes
  the camera module.

## Recommended pin assignment

| Function            | GPIO | UART              | Direction |
|---------------------|------|-------------------|-----------|
| Harp transport TX   | 1    | UART0 (default)   | OUT       |
| Harp transport RX   | 3    | UART0 (default)   | IN        |
| Harp sync RX        | 13   | UART1 (remapped)  | IN        |
| Harp sync TX        | -    | -                 | N/A (sink-only) |

## Required `sdkconfig` / `menuconfig` settings

```
CONFIG_HARP_TRANSPORT_UART=y
CONFIG_HARP_UART_PORT=0
CONFIG_HARP_UART_TX_PIN=1
CONFIG_HARP_UART_RX_PIN=3
CONFIG_HARP_UART_BAUD=921600
CONFIG_ESP_CONSOLE_NONE=y
```

## Application init snippet

```cpp
// main.cpp
#include <harp_core.h>
#include <harp_synchronizer.h>

extern "C" void app_main()
{
    // Sync: RX-only sink, no retransmission
    auto& sync = HarpSynchronizer::init(UART_NUM_1, GPIO_NUM_13,
                                        UART_PIN_NO_CHANGE);

    auto& core = HarpCore::init(WHO_AM_I,
                                HW_V_MAJOR, HW_V_MINOR,
                                ASSEMBLY_VERSION,
                                FW_V_MAJOR, FW_V_MINOR,
                                SERIAL_NUMBER, DEVICE_NAME, TAG);
    core.set_synchronizer(&sync);

    while (true)
        core.run();
}
```

## Debug output

With `CONFIG_ESP_CONSOLE_NONE=y`, `ESP_LOG` output is silenced on UART0.
For development, redirect logs to TCP:

```cpp
// Implement a custom log handler that writes to a lwip socket, then:
esp_log_set_vprintf(my_tcp_log_vprintf);
```

Alternatively, use UART1 for logs by setting
`CONFIG_ESP_CONSOLE_UART_NUM=1` and mapping UART1 TX to a free GPIO -
but this requires a second USB-UART adapter and conflicts with the sync RX
pin assignment above. Use TCP logging instead.
