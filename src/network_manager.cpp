// network_manager.cpp
// Handles Wi-Fi STA association and TCP client lifecycle.

#include "network_manager.h"
#include "nvs_reg_storage.h"

#include <string.h>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <esp_wifi.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <esp_log.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <lwip/inet.h>

static const char* kNetMgrLogTag = "NetMgr";

namespace NetworkManager {

// ── Internal state ────────────────────────────────────────────────────────────
static std::atomic<bool> s_wifi_connected{false};
static std::atomic<bool> s_tcp_connected{false};
static std::atomic<int>  s_tcp_sock{-1};
static std::atomic<bool> s_reconnect_enabled{false};
static std::atomic<bool> s_reconnect_pending{false};
static std::atomic<uint32_t> s_reconnect_attempts{0};
static std::atomic<int64_t> s_next_reconnect_us{0};

static TaskHandle_t s_task_handle = nullptr;
static esp_netif_t* s_netif_sta   = nullptr;
static RegValues* s_regs          = nullptr;

// Message to the network task
enum class NetCmd : uint8_t { APPLY, DISCONNECT };
static NetCmd s_cmd = NetCmd::DISCONNECT;

// Snapshot of config passed to apply() -- copied to avoid race
struct CfgSnapshot {
    char     ssid[32];
    char     password[64];
    uint8_t  server_ip[16];
    uint16_t server_port;
    uint8_t  net_enable_bits;
};
static CfgSnapshot s_cfg{};

// Tracks what was last successfully written to NVS so we can skip redundant writes.
static bool         s_nvs_dirty = false;
static CfgSnapshot  s_nvs_saved{};

static constexpr const char* kNvsNamespace = "harp_net";
static constexpr const char* kNvsCfgKey = "cfg_v1";

struct PersistedCfgV1 {
    uint32_t version;
    CfgSnapshot cfg;
};

static constexpr uint32_t kPersistVersion = 1;
static constexpr uint32_t kTcpReconnectBaseDelayMs = 500;
static constexpr uint32_t kTcpReconnectMaxDelayMs  = 8000;

// ── TCP TX batching (fix #1: reduce per-packet syscall overhead) ─────────────
static constexpr size_t   kTxBatchCapacity     = 4096;    // max batched bytes
static constexpr uint32_t kTxBatchFlushUs      = 500;     // auto-flush after 500µs idle
static uint8_t            s_tx_batch_buf[kTxBatchCapacity];
static size_t             s_tx_batch_len       = 0;
static bool               s_tx_flush_pending   = false;
static esp_timer_handle_t s_tx_flush_timer     = nullptr;

// Forward declaration of the internal flush routine.
static void tcp_write_impl(const uint8_t* data, size_t len);

static inline void tx_schedule_flush();

static void tx_flush_cb(void* /*arg*/)
{
    if (s_tx_batch_len > 0) {
        ESP_LOGD(kNetMgrLogTag, "TX batch auto-flush: %u bytes",
                 static_cast<unsigned>(s_tx_batch_len));
        tcp_write_impl(s_tx_batch_buf, s_tx_batch_len);
        s_tx_batch_len = 0;
    }
    s_tx_flush_pending = false;
}

static inline void tx_schedule_flush()
{
    if (s_tx_flush_pending) return;          // already queued
    if (s_tx_batch_len == 0)                { s_tx_flush_pending = false; return; }
    if (s_tx_flush_timer != nullptr) {
        esp_err_t err = esp_timer_start_once(s_tx_flush_timer, kTxBatchFlushUs);
        s_tx_flush_pending = (err == ESP_OK);
    }
}

// ── TCP reconnect scheduling (forward-declared here so TX batching helpers can call it) ──
static inline uint32_t reconnect_delay_ms(uint32_t attempt_idx)
{
    uint32_t shift = (attempt_idx > 8) ? 8 : attempt_idx;
    uint32_t delay = kTcpReconnectBaseDelayMs << shift;
    if (delay > kTcpReconnectMaxDelayMs)
        delay = kTcpReconnectMaxDelayMs;
    return delay;
}

static inline void schedule_tcp_reconnect(const char* reason)
{
    if (!s_reconnect_enabled.load())
        return;
    if (!(s_cfg.net_enable_bits & NET_CFG_ENABLE_TCP_MASK))
        return;
    if (!s_wifi_connected.load())
        return;
    if (s_cmd == NetCmd::DISCONNECT)
        return;

    uint32_t attempt_idx = s_reconnect_attempts.fetch_add(1);
    uint32_t delay_ms = reconnect_delay_ms(attempt_idx);
    int64_t now_us = esp_timer_get_time();
    s_next_reconnect_us = now_us + static_cast<int64_t>(delay_ms) * 1000;
    s_reconnect_pending = true;

    ESP_LOGW(kNetMgrLogTag,
             "Scheduling TCP reconnect (%s): attempt=%u delay=%u ms",
             reason ? reason : "n/a",
             static_cast<unsigned>(attempt_idx + 1),
             static_cast<unsigned>(delay_ms));

    if (s_task_handle)
        xTaskNotifyGive(s_task_handle);
}

// Internal: flush batch buffer to socket.
static void tcp_write_batched()
{
    if (s_tx_batch_len == 0) return;

    int fd = s_tcp_sock.load();
    if (fd < 0) {
        s_tx_batch_len = 0;
        return;
    }

    size_t offset = 0;
    while (offset < s_tx_batch_len) {
        int n = lwip_send(fd, s_tx_batch_buf + offset,
                          s_tx_batch_len - offset, 0);
        if (n > 0) {
            offset += static_cast<size_t>(n);
            continue;
        }
        ESP_LOGW(kNetMgrLogTag,
                 "tcp_write batched failed: errno %d sent=%u/%u",
                 errno,
                 static_cast<unsigned>(offset),
                 static_cast<unsigned>(s_tx_batch_len));
        int old_fd = s_tcp_sock.exchange(-1);
        if (old_fd >= 0) lwip_close(old_fd);
        s_tcp_connected = false;
        schedule_tcp_reconnect("tcp_write batched failed");
        s_tx_batch_len = 0;
        return;
    }

    ESP_LOGD(kNetMgrLogTag, "TX batch flushed: %u bytes",
             static_cast<unsigned>(s_tx_batch_len));
    s_tx_batch_len = 0;
}

// Internal: raw send (used by tcp_flush and internal flush path).
static void tcp_write_impl(const uint8_t* data, size_t len)
{
    if (!data || len == 0) return;

    int fd = s_tcp_sock.load();
    if (fd < 0) {
        ESP_LOGW(kNetMgrLogTag, "tcp_write: socket not ready");
        return;
    }

    size_t total_written = 0;
    while (total_written < len) {
        int written = lwip_send(fd, data + total_written,
                                len - total_written, 0);
        if (written > 0) {
            total_written += static_cast<size_t>(written);
            continue;
        }

        ESP_LOGW(kNetMgrLogTag,
                 "tcp_write failed: errno %d sent=%u/%u",
                 errno,
                 static_cast<unsigned>(total_written),
                 static_cast<unsigned>(len));
        int old_fd = s_tcp_sock.exchange(-1);
        if (old_fd >= 0) lwip_close(old_fd);
        s_tcp_connected = false;
        schedule_tcp_reconnect("tcp_write failed");
        return;
    }
}

// External API: accumulates data into a TX batch and auto-flushes after idle.
void tcp_write(const uint8_t* data, size_t len)
{
    if (!data || len == 0) return;

    int fd = s_tcp_sock.load();
    if (fd < 0) {
        ESP_LOGW(kNetMgrLogTag, "tcp_write: socket not ready");
        return;
    }

    // Fast path: single small write -- just send directly.
    if (len <= 128 && s_tx_batch_len == 0) {
        tcp_write_impl(data, len);
        return;
    }

    // Slow path: accumulate into batch buffer.
    size_t space = kTxBatchCapacity - s_tx_batch_len;
    if (space == 0) {
        // Buffer full -- flush and send directly to avoid stalling.
        tcp_write_batched();
        tcp_write_impl(data, len);
        return;
    }

    size_t copy = (len <= space) ? len : space;
    memcpy(s_tx_batch_buf + s_tx_batch_len, data, copy);
    s_tx_batch_len += copy;

    if (copy < len) {
        // Partially buffered -- remaining bytes go direct.
        tcp_write_impl(data + copy, len - copy);
    }

    tx_schedule_flush();
}

// Force-flush pending batch immediately. Reduces reply latency at the cost of
// losing batching gains for the next few writes (until the buffer refills).
void tcp_flush()
{
    if (s_tx_batch_len == 0) return;
    ESP_LOGD(kNetMgrLogTag, "tcp_flush: %u bytes",
             static_cast<unsigned>(s_tx_batch_len));

    // Cancel any pending auto-flush so it doesn't race with us.
    if (s_tx_flush_timer != nullptr && s_tx_flush_pending) {
        esp_timer_stop(s_tx_flush_timer);
        s_tx_flush_pending = false;
    }

    tcp_write_batched();
}

static inline void cfg_ensure_terminated(CfgSnapshot& cfg)
{
    cfg.ssid[sizeof(cfg.ssid) - 1] = '\0';
    cfg.password[sizeof(cfg.password) - 1] = '\0';
}

static inline void apply_cfg_to_regs(const CfgSnapshot& cfg)
{
    if (s_regs == nullptr)
        return;

    memcpy((void*)s_regs->R_NET_SSID, cfg.ssid, sizeof(cfg.ssid));
    memcpy((void*)s_regs->R_NET_PASSWORD, cfg.password, sizeof(cfg.password));
    memset((void*)s_regs->R_NET_CONTROLLER_ENDPOINT, 0, sizeof(s_regs->R_NET_CONTROLLER_ENDPOINT));
    memcpy((void*)s_regs->R_NET_CONTROLLER_ENDPOINT, cfg.server_ip, sizeof(cfg.server_ip));
    s_regs->R_NET_CONTROLLER_ENDPOINT[16] = static_cast<uint8_t>(cfg.server_port & 0xFFu);
    s_regs->R_NET_CONTROLLER_ENDPOINT[17] = static_cast<uint8_t>((cfg.server_port >> 8) & 0xFFu);
    s_regs->R_NET_CONFIG = static_cast<uint8_t>(cfg.net_enable_bits & NET_CFG_ENABLE_MASK);
}

// Returns true if the new config differs from what was last persisted to NVS.
static bool has_cfg_changed(const CfgSnapshot& new_cfg)
{
    if (!s_nvs_dirty)
        return true;

    return memcmp(&new_cfg, &s_nvs_saved, sizeof(CfgSnapshot)) != 0;
}

static bool save_cfg_to_nvs(const CfgSnapshot& cfg)
{
    if (!has_cfg_changed(cfg)) {
        ESP_LOGD(kNetMgrLogTag, "NVS save skipped: config unchanged");
        return true;
    }

    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        ESP_LOGW(kNetMgrLogTag, "NVS open(save) failed: %s (%d)",
                 esp_err_to_name(err),
                 static_cast<int>(err));
        return false;
    }

    PersistedCfgV1 persisted{};
    persisted.version = kPersistVersion;
    persisted.cfg = cfg;

    err = nvs_set_blob(nvs, kNvsCfgKey, &persisted, sizeof(persisted));
    if (err == ESP_OK)
        err = nvs_commit(nvs);
    nvs_close(nvs);

    if (err != ESP_OK) {
        ESP_LOGW(kNetMgrLogTag, "NVS save cfg_v1 failed: %s (%d)",
                 esp_err_to_name(err),
                 static_cast<int>(err));
        return false;
    }

    s_nvs_saved = cfg;
    s_nvs_dirty = true;

    ESP_LOGI(kNetMgrLogTag, "NVS save cfg_v1 OK");
    return true;
}

static bool load_cfg_from_nvs(CfgSnapshot* out)
{
    if (out == nullptr)
        return false;

    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(kNetMgrLogTag, "NVS load cfg_v1 skipped: namespace/key not found");
        return false;
    }
    if (err != ESP_OK) {
        ESP_LOGW(kNetMgrLogTag, "NVS open(load) failed: %s (%d)",
                 esp_err_to_name(err),
                 static_cast<int>(err));
        return false;
    }

    PersistedCfgV1 persisted{};
    size_t blob_size = sizeof(persisted);
    err = nvs_get_blob(nvs, kNvsCfgKey, &persisted, &blob_size);
    nvs_close(nvs);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(kNetMgrLogTag, "NVS load cfg_v1 skipped: key not found");
        return false;
    }
    if (err != ESP_OK) {
        ESP_LOGW(kNetMgrLogTag, "NVS load cfg_v1 failed: %s (%d)",
                 esp_err_to_name(err),
                 static_cast<int>(err));
        return false;
    }
    if (blob_size != sizeof(persisted)) {
        ESP_LOGW(kNetMgrLogTag,
                 "NVS load cfg_v1 failed: blob size mismatch got=%u expected=%u",
                 static_cast<unsigned>(blob_size),
                 static_cast<unsigned>(sizeof(persisted)));
        return false;
    }
    if (persisted.version != kPersistVersion) {
        ESP_LOGW(kNetMgrLogTag,
                 "NVS load cfg_v1 failed: version mismatch got=%u expected=%u",
                 static_cast<unsigned>(persisted.version),
                 static_cast<unsigned>(kPersistVersion));
        return false;
    }

    *out = persisted.cfg;
    cfg_ensure_terminated(*out);
    ESP_LOGI(kNetMgrLogTag, "NVS load cfg_v1 OK");
    return true;
}

static void erase_cfg_from_nvs()
{
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        ESP_LOGW(kNetMgrLogTag, "NVS open(erase) failed: %s (%d)",
                 esp_err_to_name(err),
                 static_cast<int>(err));
        return;
    }

    err = nvs_erase_key(nvs, kNvsCfgKey);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        nvs_close(nvs);
        ESP_LOGI(kNetMgrLogTag, "NVS erase cfg_v1 skipped: key not found");
        return;
    }

    if (err == ESP_OK)
        err = nvs_commit(nvs);
    nvs_close(nvs);

    if (err != ESP_OK) {
        ESP_LOGW(kNetMgrLogTag, "NVS erase cfg_v1 failed: %s (%d)",
                 esp_err_to_name(err),
                 static_cast<int>(err));
        return;
    }

    ESP_LOGI(kNetMgrLogTag, "NVS erase cfg_v1 OK");
}

static inline void clear_reconnect_policy()
{
    s_reconnect_pending = false;
    s_reconnect_attempts = 0;
    s_next_reconnect_us = 0;
}

// ── Wi-Fi event handler ───────────────────────────────────────────────────────
static void wifi_event_handler(void* arg, esp_event_base_t base,
                               int32_t id, void* data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(kNetMgrLogTag, "Wi-Fi connected to AP: %s", s_cfg.ssid);
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_wifi_connected = false;
        s_tcp_connected  = false;
        s_reconnect_pending = false;
        int fd = s_tcp_sock.exchange(-1);
        if (fd >= 0) lwip_close(fd);
        ESP_LOGW(kNetMgrLogTag, "Wi-Fi disconnected");
        // Attempt reconnect if we still hold a valid config
        if (s_cmd == NetCmd::APPLY && s_reconnect_enabled.load() && s_cfg.ssid[0] != '\0') {
            esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
                ESP_LOGW(kNetMgrLogTag,
                         "Reconnect request failed: %s (%d)",
                         esp_err_to_name(err),
                         static_cast<int>(err));
            }
        }
    }
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* ev = (ip_event_got_ip_t*)data;
        ESP_LOGI(kNetMgrLogTag, "Got IP: " IPSTR, IP2STR(&ev->ip_info.ip));
        s_wifi_connected = true;
        // Notify the network task to open the TCP socket
        if (s_task_handle) xTaskNotifyGive(s_task_handle);
    }
}

// ── Public validation utilities ───────────────────────────────────────────────
static constexpr uint8_t kV4MappedPrefix[12] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF
};

// Detects whether ip_bytes is an IPv4-mapped-to-IPv6 address.
// If so, formats the dotted-decimal form into `out` and sets *out_family = AF_INET.
// Otherwise delegates to inet_ntop for raw IPv6.
static bool format_ip(const uint8_t ip_bytes[16], char* out, socklen_t out_len, int* out_family)
{
    if (memcmp(ip_bytes, kV4MappedPrefix, sizeof(kV4MappedPrefix)) == 0) {
        snprintf(out, out_len, "%u.%u.%u.%u",
                 ip_bytes[12], ip_bytes[13], ip_bytes[14], ip_bytes[15]);
        *out_family = AF_INET;
        return true;
    }

    if (inet_ntop(AF_INET6, ip_bytes, out, out_len) == nullptr) {
        ESP_LOGE(kNetMgrLogTag, "inet_ntop failed for IPv6 address");
        *out_family = 0;
        return false;
    }
    *out_family = AF_INET6;
    return true;
}

bool validate_ip(uint8_t ip_bytes[16])
{
    if (ip_bytes == nullptr) {
        ESP_LOGW(kNetMgrLogTag, "validate_ip: null input");
        return false;
    }

    char ip_str[INET6_ADDRSTRLEN + 1] = {};
    int family = 0;
    if (!format_ip(ip_bytes, ip_str, sizeof(ip_str), &family)) {
        ESP_LOGW(kNetMgrLogTag, "validate_ip: conversion failed");
        return false;
    }

    bool ok = false;
    switch (family) {
        case AF_INET: {
            struct in_addr addr{};
            if (inet_pton(AF_INET, ip_str, &addr) == 1) {
                ok = true;
            } else {
                ESP_LOGW(kNetMgrLogTag, "validate_ip: invalid IPv4 %s", ip_str);
            }
            break;
        }
        case AF_INET6: {
            struct in6_addr addr6{};
            if (inet_pton(AF_INET6, ip_str, &addr6) == 1) {
                ok = true;
            } else {
                ESP_LOGW(kNetMgrLogTag, "validate_ip: IPv6 failed validation");
            }
            break;
        }
    }

    return ok;
}

// ── TCP connect helper ────────────────────────────────────────────────────────
static int tcp_connect(const uint8_t* server_ip, uint16_t port)
{
    char ip_str[INET6_ADDRSTRLEN + 1] = {};
    int family = AF_INET;
    if (!format_ip(server_ip, ip_str, sizeof(ip_str), &family)) {
        ESP_LOGE(kNetMgrLogTag, "failed to convert IP to string");
        return -1;
    }

    struct addrinfo hints{};
    hints.ai_family   = static_cast<int>(family);
    hints.ai_socktype = SOCK_STREAM;

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", port);

    struct addrinfo* res = nullptr;
    if (getaddrinfo(ip_str, port_str, &hints, &res) != 0 || res == nullptr) {
        ESP_LOGE(kNetMgrLogTag, "getaddrinfo failed for %s", ip_str);
        return -1;
    }

    int sock = lwip_socket(res->ai_family, res->ai_socktype, 0);
    if (sock < 0) { freeaddrinfo(res); return -1; }

    int flag = 1;
    lwip_setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));

    if (lwip_connect(sock, res->ai_addr, res->ai_addrlen) != 0) {
        ESP_LOGE(kNetMgrLogTag, "connect to %s:%u failed: errno %d", ip_str, port, errno);
        lwip_close(sock);
        freeaddrinfo(res);
        return -1;
    }

    freeaddrinfo(res);
    ESP_LOGI(kNetMgrLogTag, "TCP connected to %s:%u fd=%d", ip_str, port, sock);
    return sock;
}

// ── Network task ──────────────────────────────────────────────────────────────
static void network_task(void* /*arg*/)
{
    for (;;) {
        // Wait for explicit notifications, or for a scheduled reconnect deadline.
        TickType_t wait_ticks = portMAX_DELAY;
        if (s_reconnect_pending.load()) {
            int64_t now_us = esp_timer_get_time();
            int64_t due_us = s_next_reconnect_us.load();
            if (due_us <= now_us) {
                wait_ticks = 0;
            } else {
                uint32_t delta_ms = static_cast<uint32_t>((due_us - now_us + 999) / 1000);
                if (delta_ms == 0)
                    delta_ms = 1;
                wait_ticks = pdMS_TO_TICKS(delta_ms);
            }
        }
        ulTaskNotifyTake(pdTRUE, wait_ticks);

        if (s_cmd == NetCmd::DISCONNECT) {
            clear_reconnect_policy();
            int fd = s_tcp_sock.exchange(-1);
            if (fd >= 0) lwip_close(fd);
            s_tcp_connected = false;
            esp_wifi_disconnect();
            continue;
        }

        // APPLY: Wi-Fi is already up (IP_EVENT triggered this), try TCP
        if (!s_wifi_connected || !validate_ip(s_cfg.server_ip)) continue;
        if (!(s_cfg.net_enable_bits & NET_CFG_ENABLE_TCP_MASK)) continue;
        if (s_reconnect_pending.load()) {
            int64_t now_us = esp_timer_get_time();
            if (now_us < s_next_reconnect_us.load())
                continue;
        }

        // Close old socket if present
        int old_fd = s_tcp_sock.exchange(-1);
        if (old_fd >= 0) lwip_close(old_fd);
        s_tcp_connected = false;

        int fd = tcp_connect(s_cfg.server_ip, s_cfg.server_port);
        if (fd >= 0) {
            s_tcp_sock  = fd;
            s_tcp_connected = true;
            clear_reconnect_policy();
        } else {
            schedule_tcp_reconnect("connect failed");
        }
    }
}

// ── Public API ────────────────────────────────────────────────────────────────
void init(RegValues* regs)
{
    s_regs = regs;
    const char* hostname = (const char*)s_regs->R_DEVICE_NAME;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_netif_sta = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,  wifi_event_handler, nullptr);
    esp_event_handler_register(IP_EVENT,   IP_EVENT_STA_GOT_IP, wifi_event_handler, nullptr);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_netif_set_hostname(s_netif_sta, hostname));

    // Initialize TX batching timer.
    esp_timer_create_args_t flush_timer_args = {
        .callback              = tx_flush_cb,
        .arg                   = nullptr,
        .dispatch_method       = ESP_TIMER_TASK,
        .name                  = "tx_batch_flush",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&flush_timer_args, &s_tx_flush_timer));

    xTaskCreatePinnedToCore(network_task, "net_task", 4096, nullptr, 5, &s_task_handle, 0);
    ESP_LOGI(kNetMgrLogTag, "NetworkManager initialised");
}

void apply()
{
    if (s_regs == nullptr) {
        ESP_LOGW(kNetMgrLogTag, "NetworkManager not bound to core registers");
        return;
    }

    if (!(s_regs->R_NET_CONFIG & NET_CFG_ENABLE_WIFI_MASK)) {
        s_reconnect_enabled = false;
        clear_reconnect_policy();
        ESP_LOGI(kNetMgrLogTag, "Wi-Fi not enabled; skipping");
        return;
    }

    // Snapshot config
    memcpy(s_cfg.ssid,      (const void*)s_regs->R_NET_SSID,       sizeof(s_cfg.ssid));
    memcpy(s_cfg.password,  (const void*)s_regs->R_NET_PASSWORD,   sizeof(s_cfg.password));
    
    memcpy(s_cfg.server_ip, (const void*)s_regs->R_NET_CONTROLLER_ENDPOINT,  sizeof(s_cfg.server_ip));
    s_cfg.server_port = static_cast<uint16_t>(s_regs->R_NET_CONTROLLER_ENDPOINT[16]) |
                        (static_cast<uint16_t>(s_regs->R_NET_CONTROLLER_ENDPOINT[17]) << 8);
    s_cfg.net_enable_bits = static_cast<uint8_t>(s_regs->R_NET_CONFIG & NET_CFG_ENABLE_MASK);

    // Ensure null-termination for safety when passing to C APIs.
    cfg_ensure_terminated(s_cfg);

    if (s_cfg.password[0] != '\0')
    {
        // Keep the password out of register-backed RAM after it is consumed.
        memset((void*)s_regs->R_NET_PASSWORD, 0, sizeof(s_regs->R_NET_PASSWORD));
    }
    else
    {
        CfgSnapshot restored{};
        if (load_cfg_from_nvs(&restored))
        {
            ESP_LOGI(kNetMgrLogTag, "No password provided; using persisted password");
            memcpy(s_cfg.password, restored.password, sizeof(s_cfg.password));
        }
        else
        {
            ESP_LOGW(kNetMgrLogTag, "No password provided and no persisted password found");
        }
    }

    s_reconnect_enabled = true;
    clear_reconnect_policy();

    // (Re)configure the station
    wifi_config_t wifi_cfg{};
    memcpy(wifi_cfg.sta.ssid,     s_cfg.ssid,     sizeof(wifi_cfg.sta.ssid));
    memcpy(wifi_cfg.sta.password, s_cfg.password, sizeof(wifi_cfg.sta.password));
    wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_CONNECT) {
        ESP_LOGW(kNetMgrLogTag,
                 "esp_wifi_disconnect returned: %s (%d)",
                 esp_err_to_name(err),
                 static_cast<int>(err));
    }

    err = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(kNetMgrLogTag,
                 "esp_wifi_set_config failed: %s (%d)",
                 esp_err_to_name(err),
                 static_cast<int>(err));
        return;
    }

    err = esp_wifi_connect();
    if (err == ESP_ERR_WIFI_CONN) {
        ESP_LOGW(kNetMgrLogTag, "Wi-Fi already connecting; reusing in-flight attempt");
    } else if (err != ESP_OK) {
        ESP_LOGE(kNetMgrLogTag,
                 "esp_wifi_connect failed: %s (%d)",
                 esp_err_to_name(err),
                 static_cast<int>(err));
        return;
    }

    s_cmd = NetCmd::APPLY;
    // The task will be woken by the IP_EVENT when the association completes.
    ESP_LOGI(kNetMgrLogTag, "Connecting to SSID: %s", s_cfg.ssid);
}

void disconnect()
{
    s_cmd = NetCmd::DISCONNECT;
    s_reconnect_enabled = false;

    // Cancel and destroy the TX batch flush timer.
    if (s_tx_flush_timer != nullptr) {
        esp_timer_stop(s_tx_flush_timer);
        s_tx_flush_pending = false;
        esp_timer_delete(s_tx_flush_timer);
        s_tx_flush_timer = nullptr;
    }

    clear_reconnect_policy();
    NvsRegStorage::erase(32); // R_NET_SSID
    NvsRegStorage::erase(33); // R_NET_PASSWORD
    NvsRegStorage::erase(34); // R_NET_SERVER_IP
    NvsRegStorage::erase(35); // R_NET_SERVER_PORT
    if (s_task_handle) xTaskNotifyGive(s_task_handle);
}

bool is_wifi_connected() { return s_wifi_connected; }
bool is_tcp_connected()  { return s_tcp_connected; }
int  tcp_socket()        { return s_tcp_sock; }

// Old non-batching tcp_write removed (replaced by batch-aware version above).

int tcp_read(uint8_t* data, size_t len)
{
    int fd = s_tcp_sock.load();
    if (fd < 0 || data == nullptr || len == 0)
        return 0;

    int n = lwip_recv(fd, data, len, MSG_DONTWAIT);
    if (n > 0)
        return n;

    const char* reconnect_reason = nullptr;
    if (n == 0) {
        ESP_LOGW(kNetMgrLogTag, "TCP peer closed connection");
        reconnect_reason = "peer closed";
    } else {
        if (errno == EWOULDBLOCK || errno == EAGAIN)
            return 0;
        ESP_LOGW(kNetMgrLogTag, "tcp_read failed: errno %d", errno);
        reconnect_reason = "tcp_read failed";
    }

    int old_fd = s_tcp_sock.exchange(-1);
    if (old_fd >= 0)
        lwip_close(old_fd);
    s_tcp_connected = false;
    schedule_tcp_reconnect(reconnect_reason);
    return -1;
}

} // namespace NetworkManager
