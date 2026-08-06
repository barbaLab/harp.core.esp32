# ESP32, RP2040, and ATxmega core comparison

> [!WARNING]  
> This comparison was entirly AI generated and has not yet been checked for accuracy.
> Use it at your own risk.

This comparison reflects the public repositories and the ESP32 source reviewed for component version 0.1.0. The implementations share the Harp protocol model, but they are not drop-in build-system or hardware replacements.

| Dimension | ESP32 core | RP2040 / Pico core | ATxmega core |
| --- | --- | --- | --- |
| Primary API | C++ singleton with `HarpCApp` C-style callbacks | C++ singleton with `HarpCApp` C-style callbacks | C callback API in `hwbp_core.h` |
| Framework | ESP-IDF and FreeRTOS | Pico SDK and CMake | Atmel Studio / AVR toolchain |
| Delivered form | ESP-IDF component | Git submodule/library | Static `.a` library |
| Host transport | Native USB CDC on S2/S3 or UART on all targets | TinyUSB USB CDC | UART with CTS/RTS/RX/TX |
| Concurrent network transport | Outbound Wi-Fi TCP client | None in core | None in core |
| Parser routing | Separate serial and TCP buffers; source-aware replies | Single USB serial path | Single UART path |
| Time base | 64-bit `esp_timer` microseconds | RP2040 hardware timers | AVR timers/interrupts |
| Sync roles | Receiver, repeater, generator | Receiver documented publicly | Receiver, repeater, generator |
| Runtime model | FreeRTOS tasks, often split across two CPU cores | Cooperative polling on RP2040 | Interrupt/timer-driven embedded loop |
| Device identity | ESP32 base MAC in UID by default; override supported | UUID supplied by application | Serial/common-register model |
| Persistence | NVS for eligible core/network registers | No general persistence advertised by the public README | EEPROM save/restore hooks |
| Diagnostics | Project console or optional Bluetooth SPP on original ESP32 | Debug output over external UART because USB carries Harp | Toolchain/application dependent |
| Application address boundary | 36 because 32–35 are network extensions | Core/application boundary defined by its core | Application callbacks follow ATxmega register scheme |

## What the ESP32 port preserves

The ESP32 design is closest to the RP2040 implementation at the application boundary: both use a C++ core singleton and a C-compatible application descriptor/callback layer. This makes application register handlers conceptually portable even though the GPIO, timing, USB, and task code are platform-specific.

Like the ATxmega core, the ESP32 implements all three synchronization roles. It also preserves familiar application state callbacks and register reset/save concepts, but maps persistence to NVS rather than AVR EEPROM.

## What is new on ESP32

The largest extension is a second, concurrent Harp transport. Four reserved registers configure Wi-Fi and a remote endpoint, and the device maintains an outbound TCP connection. That required independent parsers, source-aware replies, event broadcasting, a retry state machine, and credential persistence.

ESP-IDF also changes the execution environment: callbacks run within a FreeRTOS task, and application work can run on the other CPU core. This enables camera, load-cell, or actuator workloads, but introduces task-safety, timer-lifecycle, and blocking-callback concerns that are less prominent in the smaller cores.

## Porting considerations

- A Pico application that starts at address 32 must move to 36 on ESP32.
- Pico debug output cannot share its USB CDC Harp connection; ESP32-S3 projects may use a separate console interface, while original ESP32 UART projects need another channel such as Bluetooth SPP.
- ATxmega hardware flow-control assumptions do not carry over to the default ESP32 UART configuration.
- EEPROM callbacks do not automatically become application NVS persistence. The present ESP32 storage layer excludes application registers.
- Synchronization pin timing and electrical behavior must be revalidated; the same protocol role does not imply identical peripheral implementation.
- Host software should discover or select a register schema per device rather than assuming identical extensions on all three cores.

## Sources

- [harp.core.esp32](https://github.com/barbaLab/harp.core.esp32)
- [harp-tech/core.pico](https://github.com/harp-tech/core.pico)
- [harp-tech/core.atxmega](https://github.com/harp-tech/core.atxmega)
