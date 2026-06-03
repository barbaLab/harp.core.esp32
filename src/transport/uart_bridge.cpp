#include "sdkconfig.h"
#ifdef CONFIG_HARP_TRANSPORT_UART
#include <transport/uart/uart_bridge.h>
#include <driver/uart.h>
#include <esp_log.h>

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
    installed_ = true;
    ESP_LOGI(kTag, "UART%d installed at %d baud (TX=%d RX=%d)",
             (int)kPort, kBaud, kTxPin, kRxPin);
}

int UartBridge::read(uint8_t* buf, size_t len)
{
    if (!installed_ || buf == nullptr || len == 0) return 0;
    int n = uart_read_bytes(kPort, buf, (uint32_t)len, 0 /*no wait*/);
    return (n < 0) ? 0 : n;
}

void UartBridge::write_byte(uint8_t byte)
{
    if (!installed_) return;
    uart_write_bytes(kPort, &byte, 1);
}

void UartBridge::flush()
{
    // uart_write_bytes is non-blocking; TX FIFO drains autonomously.
    // Nothing to do here; the function exists to mirror tud_cdc_write_flush().
}

bool UartBridge::connected()
{
    return installed_;
}

#endif // CONFIG_HARP_TRANSPORT_UART
