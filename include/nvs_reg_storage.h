#pragma once
// nvs_reg_storage.h
// Non-volatile register persistence via ESP-IDF NVS flash.
// Registers marked as non-volatile (RegSpecs::is_volatile == false) are
// saved to NVS on every write and restored from NVS at device startup
// before the core registers are exposed to the Harp protocol layer.
//
// IMPORTANT: this module does NOT call nvs_flash_init(). The application
// must call it exactly once (see usage notes) before calling
// NvsRegStorage::init().

#include <cstdint>
#include "core_registers.h"  // for RegValues

namespace NvsRegStorage {

/**
 * \brief Verify/prepare the "harp_regs" NVS namespace (call once during
 * boot, AFTER nvs_flash_init() has already succeeded elsewhere).
 *
 * Returns true on success, false if the namespace could not be opened
 * (e.g. corrupted partition) — in which case callers should fall back to
 * in-memory defaults and skip load()/save() calls (is_ready() will be false).
 */
bool init();

/**
 * \brief Returns true if init() succeeded and load/save/erase are safe to call.
 */
bool is_ready();

/**
 * \brief Restore a single non-volatile register value from NVS into the
 * live Registers block (via HarpCore::reg_address_to_specs()).
 *
 * Only registers flagged as non-volatile are actually read; writes to
 * volatile or unknown addresses are silently ignored. Returns true on
 * success, false if the address is invalid, volatile, or the persisted
 * key is missing/corrupted (in which case the register keeps its default).
 *
 * \param address Register address per the Harp protocol spec.
 */
bool load(uint8_t address);

/**
 * \brief Restore non-volatile register values from NVS directly into the
 * live Registers singleton (via HarpCore::reg_address_to_specs()).
 *
 * Only fields that have a valid persisted entry are overwritten; all other
 * fields retain whatever value they currently hold (typically the
 * constructor defaults). Call AFTER HarpCore's Registers block is
 * constructed but BEFORE exposing registers to the Harp protocol layer.
 */
void load();

/**
 * \brief Persist all non-volatile register values from the live Registers
 * singleton (via HarpCore::reg_address_to_specs()) into NVS flash.
 *
 * Only fields that are flagged as non-volatile are written; volatile
 * registers are skipped. Skips the flash write entirely if the persisted
 * value is unchanged (wear-leveling).
 */
void save();


/**
 * \brief Persist a single register value (by address) into NVS flash.
 *
 * Only registers flagged as non-volatile are actually written; writes to
 * volatile or unknown addresses are silently ignored. Skips the flash
 * write entirely if the persisted value is unchanged (wear-leveling).
 *
 * \param address Register address per the Harp protocol spec.
 * \param data Pointer to the raw register bytes (size matches num_bytes).
 * \param num_bytes Number of bytes for this register.
 */
void save(uint8_t address, const volatile uint8_t* data, uint8_t num_bytes);

/**
 * \brief Erase all non-volatile register entries from NVS (factory reset).
 */
void erase();

/**
 * \brief Erase a single non-volatile register entry from NVS.
 * \param address Register address per the Harp protocol spec.
 */
void erase(uint8_t address);

} // namespace NvsRegStorage
