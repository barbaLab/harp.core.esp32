#include "sdkconfig.h"
#ifdef CONFIG_HARP_TRANSPORT_UART
#include <transport/uart/uart_bridge.h>
#include <driver/uart.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>

static const char* kTag = "UartBridge";

static constexpr uart_port_t kPort  = (uart_port_t)CONFIG_HARP_UART_PORT;
static constexpr int kTxPin         = CONFIG_HARP_UART_TX_PIN;
static constexpr int kRxPin         = CONFIG_HARP_UART_RX_PIN;
static constexpr int kBaud          = CONFIG_HARP_UART_BAUD;
static constexpr int kRxBufSize     = 1024;
static constexpr int kTxBufSize     = 1024;

void UartBridge::install()
{
    if (installed_) return;

    // Delete any pre-existing driver on this port (e.g. IDF console on UART0)
    // uart_driver_delete returns ESP_ERR_INVALID_STATE if no driver is installed
    // — that is expected and harmless, so we deliberately do NOT ESP_ERROR_CHECK it.
    uart_driver_delete(kPort);

    uart_config_t cfg = {};
    cfg.baud_rate  = kBaud;
    cfg.data_bits  = UART_DATA_8_BITS;
    cfg.parity     = UART_PARITY_DISABLE;
    cfg.stop_bits  = UART_STOP_BITS_1;
    cfg.flow_ctrl  = UART_HW_FLOWCTRL_DISABLE;
    cfg.source_clk = UART_SCLK_DEFAULT;

    ESP_ERROR_CHECK(uart_param_config(kPort, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(kPort, kTxPin, kRxPin,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    ESP_ERROR_CHECK(uart_driver_install(kPort, kRxBufSize, kTxBufSize, 0,
                                        nullptr, 0));
    // Clear any stale RX bytes captured during reset/boot.
    ESP_ERROR_CHECK(uart_flush_input(kPort));
    installed_ = true;

    // DEBUG: check ring buffer immediately after install
    size_t avail = 0;
    uart_get_buffered_data_len(kPort, &avail);
    ESP_LOGI(kTag, "UART%d installed at %d baud (TX=%d RX=%d) ring bytes=%u",
             (int)kPort, kBaud, kTxPin, kRxPin, (unsigned)avail);

#if defined(CONFIG_ESP_CONSOLE_UART) && CONFIG_ESP_CONSOLE_UART
#if defined(CONFIG_ESP_CONSOLE_UART_NUM)
    if ((int)kPort == CONFIG_ESP_CONSOLE_UART_NUM)
    {
        ESP_LOGW(kTag,
                 "Harp transport UART shares console UART%d; disable or reroute console logs to avoid protocol stream pollution",
                 CONFIG_ESP_CONSOLE_UART_NUM);
    }
#endif
#endif
}

int UartBridge::read(uint8_t* buf, size_t len)
{
    if (!installed_ || buf == nullptr || len == 0) 
    {
        ESP_LOGW(kTag, "UART read called with invalid state or parameters");
        return -1;
    }
    int n = uart_read_bytes(kPort, buf, (uint32_t)len, 0 /*no wait*/);
    if (n > 0)
    {
        ESP_LOGD(kTag, "read() %d bytes (len=%u)", n, (unsigned)len);
    }

    // DEBUG: peek ring buffer after read
    size_t avail = 0;
    uart_get_buffered_data_len(kPort, &avail);
    if (avail > 0)
    {
        ESP_LOGD(kTag, "read() ring bytes after: %u", (unsigned)avail);
    }

    return (n < 0 ? 0 : n);
}

void UartBridge::write_byte(uint8_t byte)
{
    if (!installed_) return;
    uart_write_bytes(kPort, &byte, 1);
}

void UartBridge::flush()
{
    if (!installed_) return;
    // Mirror TinyUSB flush semantics by waiting briefly for TX completion.
    (void)uart_wait_tx_done(kPort, pdMS_TO_TICKS(20));
}

bool UartBridge::connected()
{
    return installed_;
}

#endif // CONFIG_HARP_TRANSPORT_UART
