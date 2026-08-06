# Integrating an application

This guide describes the application-facing contract of `harp.core.esp32`. Use the examples as executable references, but replace their checkout-specific component paths.

## 1. Define identity and application registers

Choose `whoAmI`, hardware version, firmware version, device name, and a short tag. Application register addresses start at `APP_REG_START_ADDRESS`, currently 36. Keep descriptors, backing storage, and handlers in one ordered table so address changes are reviewable.

Each register descriptor defines its element type, element count, access, and volatility metadata. The byte length is derived from type × count; a float register with three elements therefore has a 12-byte payload, not a three-byte payload.

Do not allocate addresses 32–35: they are core network extensions.

### Use one X-macro list per register module

The ESP32 applications use an X-macro convention to keep the register metadata and handler tables in the same order. Each module declares its registers once as a six-field list:

```cpp
namespace SensorAppRegs {
using HarpCAppGlobal = ::HarpCApp;

#define SENSOR_REGISTER_LIST(X, NS)                                      \
    X(NS, values.R_ENABLE, reg_type_t::U8,                               \
      HarpCAppGlobal::read_reg_generic, write_enable, false)             \
    X(NS, values.R_VALUE, reg_type_t::Float,                             \
      HarpCAppGlobal::read_reg_generic,                                  \
      HarpCAppGlobal::write_to_read_only_reg_error, true)
}
```

The global-class alias is intentional: the handler-table expansion prefixes each handler with the module namespace, so `NS::HarpCAppGlobal::read_reg_generic` resolves through that alias while custom handlers resolve directly within `NS`.

Every row has this contract:

| Field | Meaning |
| --- | --- |
| `NS` | Namespace that owns the register storage and handlers. |
| `FIELD` | Backing field, normally `values.R_<NAME>`. Its `sizeof` determines the payload length. |
| `TYPE` | Harp wire element type, such as `reg_type_t::U8` or `reg_type_t::Float`. |
| `READ_FN` | Read handler; use `HarpCApp::read_reg_generic` unless the register needs custom behavior. |
| `WRITE_FN` | Write handler, or `HarpCApp::write_to_read_only_reg_error` for a read-only register. |
| `IS_VOLATILE` | Register volatility metadata. This is not implemented yet, but will be in the future. |

The module uses the same list to derive its register count:

```cpp
#define COUNT_ONE(ns, field, type, read_fn, write_fn, is_volatile) +1
constexpr std::size_t REGISTERCOUNT =
    0 SENSOR_REGISTER_LIST(COUNT_ONE, SensorAppRegs);
#undef COUNT_ONE
```

Declare the corresponding fields in the module's `RegValues` structure and expose one `values` instance. Scalars and arrays both work: `sizeof(NS::FIELD)` becomes the descriptor length, so `float R_POSITION[2]` is an eight-byte `Float` register.

### Assemble the application map once

`app_register_map.h` assigns each module a base offset from the preceding module's `REGISTERCOUNT`, then concatenates the module lists in wire-address order:

```cpp
namespace AppRegisterMap {
constexpr std::size_t SensorBaseOffset = 0;
constexpr std::size_t OutputBaseOffset =
    SensorBaseOffset + SensorAppRegs::REGISTERCOUNT;
constexpr std::size_t TotalRegisterCount =
    OutputBaseOffset + OutputAppRegs::REGISTERCOUNT;

constexpr uint8_t SensorBaseAddress =
    APP_REG_START_ADDRESS + static_cast<uint8_t>(SensorBaseOffset);

#define APP_REGISTER_LIST(X)                 \
    SENSOR_REGISTER_LIST(X, SensorAppRegs)   \
    OUTPUT_REGISTER_LIST(X, OutputAppRegs)
}
```

The position of a row in `APP_REGISTER_LIST` defines its address:

```text
address = APP_REG_START_ADDRESS + module base offset + row index
```

This ordering is part of the public protocol. Append registers when possible; inserting or reordering a row changes the addresses of all following registers. Any separately declared `*_REL` constants and the host-side device schema must be updated to match because the X-macro expansion does not validate them.

### Generate descriptors and dispatch from the same list

Expand `APP_REGISTER_LIST` in `main.cpp` to construct both arrays passed to `HarpCApp::init()`:

```cpp
#define SPECENTRY(NS, FIELD, TYPE, READ_FN, WRITE_FN, IS_VOLATILE) \
    {reinterpret_cast<volatile uint8_t *>(&NS::FIELD),             \
     static_cast<uint8_t>(sizeof(NS::FIELD)), TYPE, IS_VOLATILE},

static RegSpecs g_app_specs[AppRegisterMap::TotalRegisterCount] = {
    APP_REGISTER_LIST(SPECENTRY)};
#undef SPECENTRY

#define FNENTRY(NS, FIELD, TYPE, READ_FN, WRITE_FN, IS_VOLATILE) \
    {NS::READ_FN, NS::WRITE_FN},

static RegFnPair g_app_fns[AppRegisterMap::TotalRegisterCount] = {
    APP_REGISTER_LIST(FNENTRY)};
#undef FNENTRY
```

Pass `g_app_specs`, `g_app_fns`, and `AppRegisterMap::TotalRegisterCount` together. Do not maintain either array by hand: a different order would attach the wrong type, storage, or handler to a wire address.

To add a register:

1. Add its backing field to the module's `RegValues` structure.
2. Add one row to that module's `*_REGISTER_LIST`, in the intended address position.
3. Implement or select its read and write handlers.
4. Update any `*_REL` constants, public register map, and host schema.
5. Verify the absolute address, payload size, access behavior, reset value, and volatility behavior on the wire.

## 2. Implement the `HarpCApp` callbacks

The application supplies callbacks for:

- application-register reads and writes;
- resetting application registers;
- handling core-register reads or writes that need application behavior;
- transitions into active, standby, speed, or invalid states;
- periodic application updates.

Generic register dispatch validates the descriptor and payload size before invoking a write handler. Custom handlers should validate semantic ranges, but their byte-length checks must use the complete payload size.

Callback work runs in the Harp task. Queue slow operations to an application task instead of blocking the callback.

## 3. Configure transport

Run `idf.py menuconfig` and select native USB or UART. With UART, make sure ESP-IDF console output does not share the Harp port. The original ESP32 examples disable the serial console and optionally direct diagnostics to Bluetooth SPP.

USB CDC is available on ESP32-S2/S3. UART is available on every target supported by the component.

## 4. Configure synchronization

Create a `HarpSynchronizer::Config` with the UART number, RX/TX pins, hardware timestamp pin, supported roles, and default role. A receiver needs RX; a generator needs TX. A repeater needs both.

Use pins compatible with the board voltage and avoid conflicts with flash, PSRAM, USB, cameras, or other peripherals. Synchronization is board-specific and should not be enabled from a reusable component manifest without a documented pin assignment.

## 5. Start tasks

A practical layout is:

```cpp
void harp_task(void*) {
    auto& core = HarpCore::instance();
    for (;;) {
        core.run();
        vTaskDelay(1);
    }
}
```

Initialize application hardware and register defaults before starting the Harp task. If a module creates its own FreeRTOS task or timer, make its reset routine idempotent: Harp reset messages can invoke it more than once.

## 6. Emit events safely

Only emit application events while the core is active. Use the core message builders so timestamps and framing are consistent. Events sent outside request dispatch are broadcast to USB/UART and TCP.

For asynchronous actuators, acknowledge a valid command immediately, perform the movement in the application task, then emit an event when the commanded state is reached. Explicitly document what happens to a second command while busy.

## 7. Plan persistence

Core NVS persistence does not currently include application registers. Until that changes, either:

- mark app registers volatile and document their reset defaults; or
- implement application-owned NVS with schema/version migration and bounded write frequency.

Do not label a setting persistent solely because its descriptor has `is_volatile = false`.

## Integration checklist

- [ ] The component dependency points to the repository root.
- [ ] The chosen host transport does not share a console port.
- [ ] App addresses begin at 36 and match the host schema.
- [ ] Every app register appears once in a module X-macro list.
- [ ] `APP_REGISTER_LIST` order, module base offsets, and `*_REL` constants agree.
- [ ] `g_app_specs` and `g_app_fns` are generated from the same aggregate list.
- [ ] Multi-element handler lengths are expressed in bytes.
- [ ] Reset callbacks are safe to call repeatedly.
- [ ] Slow hardware work is queued out of Harp callbacks.
- [ ] Synchronization pins and electrical levels are documented.
- [ ] App persistence behavior is tested across a reboot.
- [ ] Both reply routing and event broadcasting are tested with TCP plus serial connected.
