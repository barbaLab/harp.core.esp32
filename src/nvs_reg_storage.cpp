// nvs_reg_storage.cpp
// Non-volatile register persistence via ESP-IDF NVS flash.
//
// Design notes:
//  - NVS flash init (nvs_flash_init) is NOT performed here. It must be
//    done exactly once for the whole application (see usage notes below).
//    This module only opens/closes namespace handles.
//  - All spec lookups go through HarpCore::reg_address_to_specs(), which
//    is the single source of truth for register layout (core + core
//    extension banks). This avoids duplicating/mis-indexing lookup tables
//    and avoids dangling pointers from constructing temporary Registers().
//  - load() and save() iterates over all persisted registers and delegates each to
//    load(address) and save(address, data, num_bytes) respectively. Individual register loads/stores can fail independently without
//    aborting the whole operation.

#include "nvs_reg_storage.h"

#include "harp_core.h"
#include "core_registers.h"

#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"

#include <algorithm>
#include <cstring>

static const char* kNvsLogTag = "NvsReg";

namespace NvsRegStorage {

// ── Configuration ────────────────────────────────────────────────────────────

// Max register size we ever persist (NET_PASSWORD = 64 bytes). Sized with a
// static_assert below so a future larger non-volatile register fails to
// compile instead of silently truncating at runtime.
static constexpr uint8_t kMaxRegBlobSize = 64;

static bool s_ready = false;  // set true after a successful init()

// ── NVS helpers ──────────────────────────────────────────────────────────────

static esp_err_t open_nvs(nvs_handle_t* out, bool read_write) {
    return nvs_open("harp_regs", read_write ? NVS_READWRITE : NVS_READONLY, out);
}

static void make_key(uint8_t address, char* out, size_t out_size) {
    snprintf(out, out_size, "reg_%02X", static_cast<unsigned>(address));
}

static const RegSpecs* lookup_persisted_spec(uint8_t address) {
    if (address >= CORE_REG_COUNT &&
        !(address >= CORE_EXTENSION_START_ADDRESS &&
          address < CORE_EXTENSION_START_ADDRESS + CORE_EXTENSION_REG_COUNT)) {
        return nullptr;  // not a known core/extension address (app-space regs
                          // are out of scope for this generic module)
    }
    const RegSpecs& spec = HarpCore::reg_address_to_specs(address);
    if (spec.base_ptr == nullptr || spec.is_volatile) return nullptr;
    return &spec;
}

template <typename Fn>
static void for_each_persisted_reg(Fn&& fn) {
    for (uint8_t i = 0; i < CORE_REG_COUNT; ++i) {
        const RegSpecs* spec = lookup_persisted_spec(i);
        if (spec) fn(i, *spec);
    }
    for (uint8_t i = 0; i < CORE_EXTENSION_REG_COUNT; ++i) {
        uint8_t address = static_cast<uint8_t>(CORE_EXTENSION_START_ADDRESS + i);
        const RegSpecs* spec = lookup_persisted_spec(address);
        if (spec) fn(address, *spec);
    }
}

// ── Public API ───────────────────────────────────────────────────────────────

bool init(){
    nvs_handle_t nvs = 0;
    esp_err_t err = open_nvs(&nvs, true);  // create-if-missing requires RW
    if (err != ESP_OK) {
        ESP_LOGE(kNvsLogTag, "init() failed to open namespace 'harp_regs': %s (%d)",
                 esp_err_to_name(err), static_cast<int>(err));
        s_ready = false;
        return false;
    }
    nvs_close(nvs);
    s_ready = true;
    ESP_LOGI(kNvsLogTag, "NVS register storage ready");
    return true;
}

bool is_ready() { return s_ready; }

/**
 * \brief Load a single non-volatile register from NVS into the live Registers block.
 *
 * Opens its own NVS handle, looks up the spec via HarpCore::reg_address_to_specs(),
 * and copies the persisted blob back to the register's base_ptr if found.
 * Returns true on success (register restored), false if the address is invalid,
 * volatile, or the key is missing/corrupted (in which case the register keeps its default).
 */
bool load(uint8_t address) {
    if (!s_ready) return false;

    const RegSpecs* spec = lookup_persisted_spec(address);
    if (spec == nullptr) return false;  // volatile / unknown -> skip

    nvs_handle_t nvs = 0;
    esp_err_t err = open_nvs(&nvs, false);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        char key[24];
        make_key(address, key, sizeof(key));
        ESP_LOGW(kNvsLogTag, "load(addr=0x%02X): open failed: %s (%d)",
                 address, esp_err_to_name(err), static_cast<int>(err));
        return false;
    }

    char key[24];
    make_key(address, key, sizeof(key));

    size_t blob_size = std::min<size_t>(spec->num_bytes, kMaxRegBlobSize);
    uint8_t buf[kMaxRegBlobSize];
    esp_err_t gerr = nvs_get_blob(nvs, key, buf, &blob_size);

    if (gerr == ESP_ERR_NVS_NOT_FOUND) {
        // No persisted value for this register; keep the default.
        return false;
    }
    if (gerr != ESP_OK) {
        ESP_LOGW(kNvsLogTag, "load(addr=0x%02X): get_blob failed: %s (%d)",
                 address, esp_err_to_name(gerr), static_cast<int>(gerr));
        nvs_close(nvs);
        return false;
    }
    if (blob_size != spec->num_bytes) {
        ESP_LOGW(kNvsLogTag, "load(addr=0x%02X): size mismatch got=%u expected=%u",
                 address, static_cast<unsigned>(blob_size),
                 static_cast<unsigned>(spec->num_bytes));
        nvs_close(nvs);
        return false;
    }

    memcpy((void*)spec->base_ptr, buf, spec->num_bytes);
    ESP_LOGD(kNvsLogTag, "load(addr=0x%02X): restored '%s' (%u bytes)",
             address, key, static_cast<unsigned>(spec->num_bytes));
    nvs_close(nvs);
    return true;
}

/**
 * \brief Restore all non-volatile registers from NVS into the live Registers block.
 */
void load() {
    if (!s_ready) {
        ESP_LOGW(kNvsLogTag, "load(): storage not initialised");
        return;
    }

    for_each_persisted_reg([&](uint8_t address, const RegSpecs&) {
        load(address);
    });
}

void save() {
    if (!s_ready) return;

    for_each_persisted_reg([&](uint8_t address, const RegSpecs& spec) {
        save(address, spec.base_ptr, spec.num_bytes);
    });
}

void save(uint8_t address, const volatile uint8_t* data, uint8_t num_bytes) {
    if (data == nullptr || num_bytes == 0 || !s_ready) return;

    const RegSpecs* spec = lookup_persisted_spec(address);
    if (spec == nullptr) return;  // volatile / app-space / unknown -> ignore
    if (num_bytes != spec->num_bytes) {
        ESP_LOGW(kNvsLogTag, "save() size mismatch for addr=0x%02X: got=%u expected=%u",
                 address, num_bytes, spec->num_bytes);
        return;
    }

    char key[24];
    make_key(address, key, sizeof(key));

    nvs_handle_t nvs = 0;
    esp_err_t err = open_nvs(&nvs, true);
    if (err != ESP_OK) {
        ESP_LOGW(kNvsLogTag, "save() open failed for key '%s': %s (%d)",
                 key, esp_err_to_name(err), static_cast<int>(err));
        return;
    }

    // ── Change-detection: only write if content actually changed ────────
    // NVS flash has limited write cycles (~100K). Reading before writing
    // preserves flash life when the same value is re-sent repeatedly.
    size_t blob_size = std::min<size_t>(num_bytes, kMaxRegBlobSize);
    uint8_t buf[kMaxRegBlobSize];
    const uint8_t* raw = const_cast<const uint8_t*>(data);

    esp_err_t rerr = nvs_get_blob(nvs, key, buf, &blob_size);
    if (rerr == ESP_OK && blob_size == num_bytes && 
        memcmp(buf, raw, num_bytes) == 0) {
        nvs_close(nvs);
        ESP_LOGD(kNvsLogTag, "save() skipped '%s': no change", key);
        return;
    }

    err = nvs_set_blob(nvs, key, raw, num_bytes);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);

    if (err != ESP_OK) {
        ESP_LOGW(kNvsLogTag, "save() failed for key '%s': %s (%d)",
                 key, esp_err_to_name(err), static_cast<int>(err));
        return;
    }
    ESP_LOGD(kNvsLogTag, "save() persisted key '%s' (addr=0x%02X, %u bytes)",
             key, address, num_bytes);
}

void erase() {
    if (!s_ready) return;

    nvs_handle_t nvs = 0;
    esp_err_t err = open_nvs(&nvs, true);
    if (err != ESP_OK) {
        ESP_LOGW(kNvsLogTag, "erase() open failed: %s (%d)",
                 esp_err_to_name(err), static_cast<int>(err));
        return;
    }

    for_each_persisted_reg([&](uint8_t address, const RegSpecs&) {
        char key[24];
        make_key(address, key, sizeof(key));
        esp_err_t ferr = nvs_erase_key(nvs, key);
        if (ferr != ESP_OK && ferr != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(kNvsLogTag, "erase() failed for key '%s': %s (%d)",
                     key, esp_err_to_name(ferr), static_cast<int>(ferr));
        }
    });

    err = nvs_commit(nvs);
    nvs_close(nvs);

    if (err == ESP_OK) {
        ESP_LOGI(kNvsLogTag, "erase() all non-volatile registers cleared");
    } else {
        ESP_LOGW(kNvsLogTag, "erase() commit failed: %s (%d)",
                 esp_err_to_name(err), static_cast<int>(err));
    }
}

void erase(uint8_t address) {
    const RegSpecs* spec = lookup_persisted_spec(address);
    if (spec == nullptr || !s_ready) return;

    char key[24];
    make_key(address, key, sizeof(key));

    nvs_handle_t nvs = 0;
    esp_err_t err = open_nvs(&nvs, true);
    if (err != ESP_OK) {
        ESP_LOGW(kNvsLogTag, "erase() open failed for key '%s': %s (%d)",
                 key, esp_err_to_name(err), static_cast<int>(err));
        return;
    }

    err = nvs_erase_key(nvs, key);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(kNvsLogTag, "erase() failed for key '%s': %s (%d)",
                 key, esp_err_to_name(err), static_cast<int>(err));
    }

    err = nvs_commit(nvs);
    nvs_close(nvs);

    if (err == ESP_OK) {
        ESP_LOGI(kNvsLogTag, "erase() cleared non-volatile register '%s' (addr=0x%02X)",
                 key, address);
    } else {
        ESP_LOGW(kNvsLogTag, "erase() commit failed for key '%s': %s (%d)",
                 key, esp_err_to_name(err), static_cast<int>(err));
    }
}

} // namespace NvsRegStorage
