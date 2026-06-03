#pragma once
#include "sdkconfig.h"
#ifdef CONFIG_HARP_TRANSPORT_UART

#include <stdint.h>
#include <stddef.h>
#include <driver/uart.h>

/**
 * Minimal static UART backend replacing TinyUSB CDC for non-S2/S3 targets.
 * Port, pins, and baud rate are taken from Kconfig at compile time.
 * Call install() once before HarpCore runs. All other functions mirror the
 * tud_cdc_* call sites in harp_core.cpp.
 */
class UartBridge {
public:
    UartBridge() = delete;

    /** Install the IDF UART driver. Called once from HarpCore constructor. */
    static void install();

    /**
     * Read up to `len` bytes into `buf`.
     * Returns number of bytes read, or 0 if none available.
     */
    static int read(uint8_t* buf, size_t len);

    /** Write a single byte (mirrors tud_cdc_write_char). */
    static void write_byte(uint8_t byte);

    /** Flush the TX FIFO (mirrors tud_cdc_write_flush). No-op for UART. */
    static void flush();

    /**
     * Returns true once install() has been called.
     * UART has no host-enumeration handshake, so "connected" == "driver ready".
     */
    static bool connected();

private:
    static inline bool installed_ = false;
};

#endif // CONFIG_HARP_TRANSPORT_UART