#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"

#include "esp_log.h"
#include "esp_err.h"
#include "nvs_flash.h"

#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_spp_api.h"

#define BT_LOG_DEVICE_NAME "ESP32CAM-LOG"
#define BT_LOG_SERVICE_NAME "ESP32CAM-SPP-LOG"

#define LOG_RINGBUF_SIZE 8192
#define LOG_LINE_MAX     256
#define SPP_CHUNK_MAX    512

#if CONFIG_LOG_DEFAULT_LEVEL >= ESP_LOG_DEBUG
constexpr UBaseType_t kBtLoggerTaskPriority = 8;  // elevated in debug builds
#else
constexpr UBaseType_t kBtLoggerTaskPriority = 2;  // background in production
#endif

static RingbufHandle_t s_log_rb;
static TaskHandle_t s_spp_log_task;

static vprintf_like_t s_old_vprintf = NULL;

static uint32_t s_spp_handle = 0;
static volatile bool s_spp_connected = false;
static volatile bool s_spp_can_write = true;

static int bt_log_vprintf(const char *fmt, va_list args)
{
    char line[LOG_LINE_MAX];

    va_list copy;
    va_copy(copy, args);
    int len = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);

    if (len > 0 && s_log_rb) {
        size_t n = len < sizeof(line) ? len : sizeof(line) - 1;

        // Non-blocking. Drop log line if buffer is full.
        xRingbufferSend(s_log_rb, line, n, 0);
    }

    // Optional: keep UART logs too.
    if (s_old_vprintf) {
        return s_old_vprintf(fmt, args);
    }

    return len;
}

static void spp_log_task(void *arg)
{
    while (true) {
        size_t len = 0;
        uint8_t *data = xRingbufferReceive(s_log_rb, &len, portMAX_DELAY);
        if (!data) {
            continue;
        }

        if (s_spp_connected) {
            size_t offset = 0;

            while (offset < len && s_spp_connected) {
                while (!s_spp_can_write && s_spp_connected) {
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(200));
                }

                if (!s_spp_connected) {
                    break;
                }

                size_t chunk = len - offset;
                if (chunk > SPP_CHUNK_MAX) {
                    chunk = SPP_CHUNK_MAX;
                }

                s_spp_can_write = false;

                esp_err_t err = esp_spp_write(
                    s_spp_handle,
                    chunk,
                    data + offset
                );

                if (err == ESP_OK) {
                    offset += chunk;
                } else {
                    s_spp_can_write = true;
                    break;
                }
            }
        }

        vRingbufferReturnItem(s_log_rb, data);
    }
}

static void spp_cb(esp_spp_cb_event_t event, esp_spp_cb_param_t *param)
{
    switch (event) {
    case ESP_SPP_INIT_EVT:
        esp_bt_gap_set_device_name(BT_LOG_DEVICE_NAME);
        esp_bt_gap_set_scan_mode(
            ESP_BT_CONNECTABLE,
            ESP_BT_GENERAL_DISCOVERABLE
        );

        esp_spp_start_srv(
            ESP_SPP_SEC_NONE,
            ESP_SPP_ROLE_SLAVE,
            0,
            BT_LOG_SERVICE_NAME
        );
        break;

    case ESP_SPP_SRV_OPEN_EVT:
        s_spp_handle = param->srv_open.handle;
        s_spp_connected = true;
        s_spp_can_write = true;
        if (s_spp_log_task) {
            xTaskNotifyGive(s_spp_log_task);
        }
        break;

    case ESP_SPP_CLOSE_EVT:
        s_spp_connected = false;
        s_spp_handle = 0;
        s_spp_can_write = true;
        break;

    case ESP_SPP_WRITE_EVT:
        s_spp_can_write = !param->write.cong;
        if (s_spp_log_task) {
            xTaskNotifyGive(s_spp_log_task);
        }
        break;

    case ESP_SPP_CONG_EVT:
        s_spp_can_write = !param->cong.cong;
        if (s_spp_can_write && s_spp_log_task) {
            xTaskNotifyGive(s_spp_log_task);
        }
        break;

    default:
        break;
    }
}

void bt_log_init(void)
{
    s_log_rb = xRingbufferCreate(LOG_RINGBUF_SIZE, RINGBUF_TYPE_BYTEBUF);
    configASSERT(s_log_rb);

    xTaskCreatePinnedToCore(
        spp_log_task,
        "spp_log_task",
        4096,
        NULL,
        kBtLoggerTaskPriority,
        &s_spp_log_task,
        1
    );

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(ret);
    }

    // Classic-only: release BLE controller memory.
    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();

    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));

    ESP_ERROR_CHECK(esp_bluedroid_init());
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    ESP_ERROR_CHECK(esp_spp_register_callback(spp_cb));

    esp_spp_cfg_t spp_cfg = {
        .mode = ESP_SPP_MODE_CB,
        .enable_l2cap_ertm = true,
        .tx_buffer_size = 0,
    };

    ESP_ERROR_CHECK(esp_spp_enhanced_init(&spp_cfg));

    s_old_vprintf = esp_log_set_vprintf(bt_log_vprintf);
}