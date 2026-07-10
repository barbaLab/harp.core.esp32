#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <esp_log.h>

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
    constexpr char kDeviceName[] = "ESP32-S3";
    constexpr uint8_t kTag[] = "example";

    // Set true to lock Harp time to an external sync pulse source.
    constexpr bool kEnableUartSync = false;
    constexpr uart_port_t kSyncUartPort = UART_NUM_1;
    constexpr gpio_num_t kSyncUartRxPin = GPIO_NUM_4;
    constexpr gpio_num_t kSyncUartTxPin = GPIO_NUM_5;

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
        sync_cfg.sync_tx_gpio = kSyncUartTxPin; // needed for repeater/generator variant
        sync_cfg.hw_timestamp_enabled = true;
        sync_cfg.capability_bits =
            CLOCK_CFG_REP_ABLE_MASK |
            CLOCK_CFG_GEN_ABLE_MASK;
        sync_cfg.default_mode_bits =
            CLOCK_CFG_CLK_REP_MASK; // start as repeater, not generator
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