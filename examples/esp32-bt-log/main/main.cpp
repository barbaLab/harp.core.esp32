#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <esp_log.h>
#include "bt_log_bridge.h"

#include <harp_core.h>
#include <harp_synchronizer.h>

namespace
{
    constexpr char kMainLogTag[] = "main";

    constexpr uint16_t kWhoAmI = 0x0001;
    constexpr uint8_t kHwVersionMajor = 1;
    constexpr uint8_t kHwVersionMinor = 0;
    constexpr uint8_t kAssemblyVersion = 1;
    constexpr uint8_t kFwVersionMajor = 0;
    constexpr uint8_t kFwVersionMinor = 1;
    constexpr uint16_t kSerialNumber = 1;
    constexpr char kDeviceName[] = "ESP32";
    constexpr uint8_t kTag[] = "example-bt-log";

    // Set true to lock Harp time to an external sync pulse source.
    constexpr bool kEnableUartSync = true;
    constexpr uart_port_t kSyncUartPort = UART_NUM_2;
    constexpr gpio_num_t kSyncUartRxPin = GPIO_NUM_2;

    // Keep this low to preserve USB/Harp responsiveness.
    constexpr TickType_t kCoreLoopDelayTicks = 1;

    constexpr uint32_t kCoreTaskStackWords = 4096;
    constexpr UBaseType_t kCoreTaskPriority = 8;
    constexpr BaseType_t kCoreTaskCore = 1;

    void core_task(void * /*arg*/)
    {
        while (true)
        {
            HarpCore::instance().run();
            vTaskDelay(kCoreLoopDelayTicks);
        }
    }
}

extern "C" void app_main(void)
{
    bt_log_init();
    // Short boot delay — useful for USB enumeration / logging capture
    for (int remaining = 3; remaining > 0; --remaining)
    {
        ESP_LOGI(kMainLogTag, "Starting in %d...", remaining);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    ESP_LOGI(kMainLogTag, "app_main start");

    HarpCore::init(
        kWhoAmI,
        kHwVersionMajor, kHwVersionMinor,
        kFwVersionMajor, kFwVersionMinor,
        kDeviceName,
        kTag);

    ESP_LOGI(kMainLogTag, "HarpCore initialized (core-only mode)");

    if (kEnableUartSync)
    {
        HarpSynchronizer::Config sync_cfg = {};
        sync_cfg.uart_id = kSyncUartPort;
        sync_cfg.sync_rx_gpio = kSyncUartRxPin;
        sync_cfg.hw_timestamp_enabled = true;
        sync_cfg.capability_bits = 0;
        sync_cfg.default_mode_bits = 0;

        auto &sync = HarpSynchronizer::init(sync_cfg);
        HarpCore::set_synchronizer(&sync);
        ESP_LOGI(kMainLogTag, "UART synchronizer enabled on uart=%d rx_pin=%u",
                 static_cast<int>(kSyncUartPort), static_cast<unsigned>(kSyncUartRxPin));
    }

    const BaseType_t core_task_ok = xTaskCreatePinnedToCore(
        core_task,
        "core_task",
        kCoreTaskStackWords,
        nullptr,
        kCoreTaskPriority,
        nullptr,
        kCoreTaskCore);

    if (core_task_ok != pdPASS)
    {
        ESP_LOGE(kMainLogTag, "Failed to create core task: %d",
                 static_cast<int>(core_task_ok));
        while (true)
        {
            vTaskDelay(portMAX_DELAY);
        }
    }

    vTaskDelete(nullptr);
}