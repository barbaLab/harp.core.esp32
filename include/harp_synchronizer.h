#ifndef HARP_SYNCHRONIZER_H
#define HARP_SYNCHRONIZER_H

#include <cstdint>
#include <cstring>

#include <driver/gpio.h>
#include <driver/uart.h>
#include <driver/rmt_rx.h>
#include <esp_timer.h>
#include <esp_intr_alloc.h>
#include <hal/uart_ll.h>

#include "core_reg_bits.h"
#include "core_registers.h"
#include "harp_message.h"

#ifdef DEBUG
#include <cstdio>
#endif

#define HARP_SYNC_BAUDRATE (100'000UL)
#define HARP_SYNC_DATA_BITS (8)
#define HARP_SYNC_STOP_BITS (1)

#define HARP_SYNC_PACKET_BYTES (6U)
#define HARP_SYNC_BYTE_US (100ULL)              // 1 byte @ 100kbps, 8N1
#define HARP_SYNC_PACKET_US (600ULL)
#define HARP_SYNC_OFFSET_US (672ULL)            // last byte starts 672us before boundary
#define HARP_SYNC_LAST_BYTE_LEAD_US (HARP_SYNC_BYTE_US * (HARP_SYNC_PACKET_BYTES - 1)) // 500us

#define HARP_SYNC_RMT_RESOLUTION_HZ (1'000'000UL)
#define HARP_SYNC_RMT_SYMBOL_CAPACITY (128U)
#define HARP_SYNC_RMT_MIN_NS (2'000UL)
#define HARP_SYNC_RMT_MAX_NS (150'000UL)
#define HARP_SYNC_RMT_FRAME_TOL_US (120ULL)

// Forward declaration; HarpCore owns all registers, synchronizer reads/writes
// them through its static accessor interface.
class HarpCore;

class HarpSynchronizer
{
public:
    enum SyncState
    {
        WAIT_HEADER_0,
        WAIT_HEADER_1,
        WAIT_SEC_0,
        WAIT_SEC_1,
        WAIT_SEC_2,
        WAIT_SEC_3,
        FRAME_COMPLETE
    };

    struct Config
    {
        uart_port_t uart_id;
        gpio_num_t sync_rx_gpio;
        gpio_num_t sync_tx_gpio;      // only wired up if REP_ABLE or GEN_ABLE
        bool hw_timestamp_enabled;

        // Compile-time / board-level capabilities selected in app/main.
        // Only *_ABLE bits belong here.
        uint8_t capability_bits;

        // Optional default runtime mode bits selected in app/main.
        // Only CLK_REP / CLK_GEN bits are used.
        uint8_t default_mode_bits;
    };

private:
    HarpSynchronizer(const Config& config);
    ~HarpSynchronizer();

public:
    HarpSynchronizer() = delete;
    HarpSynchronizer(HarpSynchronizer& other) = delete;
    void operator=(const HarpSynchronizer& other) = delete;

    static HarpSynchronizer& init(const Config& config);
    static HarpSynchronizer& instance() { return *self; }

    // ---------------------------------------------------------------------
    // Register-aware API for HarpCore.
    // HarpCore::regs remains the sole storage for TIMESTAMP_SECOND,
    // TIMESTAMP_MICRO, CLOCK_CONFIG and TIMESTAMP_OFFSET; the synchronizer
    // only computes/validates values and writes them back through HarpCore.
    // ---------------------------------------------------------------------

    static inline bool handles_core_register(uint8_t address)
    {
        return address == TIMESTAMP_SECOND
            || address == TIMESTAMP_MICRO
            || address == CLOCK_CONFIG
            || address == TIMESTAMP_OFFSET;
    }

    // Push the live-computed second/micro into HarpCore::regs. Call before
    // any reply/read of those two registers.
    static void refresh_timestamp_registers();

    // Consume a core register write directed at synchronizer-owned
    // clock-related registers. Returns true when the register was handled.
    // Assumes address/type/length were already validated at reception.
    static bool write_core_register(msg_t& msg);

    static bool set_clock_config_reg(uint8_t requested);
    static bool set_timestamp_second_reg(uint32_t second_reg);

    // ---------------------------------------------------------------------
    // Time conversion helpers
    // ---------------------------------------------------------------------

    static inline uint64_t system_to_harp_us_64(uint64_t system_time_us)
    {
        return system_time_us - self->offset_us_64_;
    }

    static inline uint64_t harp_to_system_us_64(uint64_t harp_time_us)
    {
        return harp_time_us + self->offset_us_64_;
    }

    static inline uint32_t harp_to_system_us_32(uint64_t harp_time_us)
    { return uint32_t(harp_to_system_us_64(harp_time_us)); }

    static inline uint64_t time_us_64()
    { return system_to_harp_us_64((uint64_t)esp_timer_get_time()); }

    static inline uint32_t time_us_32()
    { return uint32_t(time_us_64()); }

    static inline uint32_t timestamp_second()
    { return uint32_t(time_us_64() / 1'000'000ULL); }

    static inline uint16_t timestamp_micro()
    {
        const uint32_t sub_us = uint32_t(time_us_64() % 1'000'000ULL);
        return uint16_t(sub_us / 32U);
    }

    static bool is_locked();
    static void set_harp_time_us_64(uint64_t harp_time_us);

    static inline bool is_synced()
    { return self->has_synced_; }

    static inline bool repeater_capable()
    { return (self->capability_bits_ & CLOCK_CFG_REP_ABLE_MASK) != 0; }

    static inline bool generator_capable()
    { return (self->capability_bits_ & CLOCK_CFG_GEN_ABLE_MASK) != 0; }

private:
    uint8_t sanitize_clock_config_(uint8_t requested) const;
    esp_err_t start_rmt_receive_();
    void reset_capture_metadata_();

    // Receive path.
    static void uart_rx_callback();
    static void IRAM_ATTR uart_rx_callback_isr(void* arg);
    static void IRAM_ATTR gpio_sync_edge_isr(void* arg);
    static bool rmt_rx_done_callback(rmt_channel_handle_t channel,
                                      const rmt_rx_done_event_data_t* edata,
                                      void* user_data);

    // Transmit path (generator + repeater), timer-dispatched for accuracy.
    void configure_tx_pin_();
    void arm_dispatch_for_second_(uint32_t second_value, bool reschedule_next);
    static void IRAM_ATTR tx_dispatch_isr_(void* arg);
    void on_clock_config_applied_(uint8_t old_cfg, uint8_t new_cfg);

private:
    static inline HarpSynchronizer* self = nullptr;

    Config config_;
    intr_handle_t uart_intr_handle_;
    rmt_channel_handle_t rmt_rx_chan_;

    // Receiver state.
    volatile SyncState state_;
    volatile bool new_timestamp_;
    volatile uint64_t offset_us_64_;
    volatile bool has_synced_;
    alignas(uint32_t) volatile uint8_t sync_data_[4];

    uint8_t capability_bits_;

    volatile bool has_last_encoded_sec_;
    volatile uint32_t last_encoded_sec_;

    volatile bool frame_start_pending_;
    volatile uint64_t frame_start_system_us_;
    volatile bool rmt_frame_done_;
    volatile bool rmt_frame_valid_;
    volatile uint32_t rmt_frame_duration_us_;

    rmt_symbol_word_t rmt_symbols_[HARP_SYNC_RMT_SYMBOL_CAPACITY];

    // Transmitter state.
    esp_timer_handle_t tx_timer_;
    uint8_t tx_packet_[HARP_SYNC_PACKET_BYTES];
    volatile bool tx_pin_ready_;
    volatile bool generator_running_;

    friend class HarpCore;
};

#endif // HARP_SYNCHRONIZER_H