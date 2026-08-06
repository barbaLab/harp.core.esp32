#include "harp_synchronizer.h"
#include "harp_core.h"

#include <algorithm>

HarpSynchronizer::HarpSynchronizer(const Config& config)
: config_{config},
  rmt_rx_chan_{nullptr},
  state_{WAIT_HEADER_0},
  new_timestamp_{false},
  offset_us_64_{0},
  has_synced_{false},
  sync_data_{0, 0, 0, 0},
  capability_bits_{uint8_t(config.capability_bits &
      (CLOCK_CFG_REP_ABLE_MASK | CLOCK_CFG_GEN_ABLE_MASK))},
  has_last_encoded_sec_{false},
  last_encoded_sec_{0},
  last_transmitted_sec_{0},
  frame_start_pending_{false},
  frame_start_system_us_{0},
  rmt_frame_done_{false},
  rmt_frame_valid_{false},
  rmt_frame_duration_us_{0},
  rmt_symbols_{},
  tx_timer_{nullptr},
  tx_packet_{0xAA, 0xAF, 0, 0, 0, 0},
  tx_pin_ready_{false},
  generator_running_{false}
{
    if (self == nullptr) self = this;

    // CLOCK_CONFIG lives in HarpCore::regs; seed it through the same
    // sanitize path used for runtime writes.
    const uint8_t sanitized = sanitize_clock_config_(config.default_mode_bits | CLOCK_CFG_UNLOCK_MASK);
    HarpCore::set_clock_config_reg(sanitized);

    gpio_config_t io_cfg = {};
    io_cfg.pin_bit_mask = (1ULL << config_.sync_rx_gpio);
    io_cfg.mode = GPIO_MODE_INPUT;
    io_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    io_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_cfg.intr_type = config_.hw_timestamp_enabled ? GPIO_INTR_NEGEDGE : GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&io_cfg));

    if (config_.hw_timestamp_enabled) {
        esp_err_t gpio_isr_ret = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
        if (gpio_isr_ret == ESP_OK || gpio_isr_ret == ESP_ERR_INVALID_STATE) {
            gpio_isr_handler_add(config_.sync_rx_gpio, gpio_sync_edge_isr, nullptr);
        }
    }

    // Configure UART for the sync protocol. The RX path is always enabled; the TX path is only enabled if this board can generate or repeat.
    uart_config_t uart_cfg = {};
    uart_cfg.baud_rate = HARP_SYNC_BAUDRATE;
    uart_cfg.data_bits = UART_DATA_8_BITS;
    uart_cfg.parity = UART_PARITY_DISABLE;
    uart_cfg.stop_bits = UART_STOP_BITS_1;
    uart_cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    uart_cfg.source_clk = UART_SCLK_DEFAULT;
    ESP_ERROR_CHECK(uart_param_config(config_.uart_id, &uart_cfg));

    // Wire RX always; wire TX only if this board can generate or repeat.
    const bool tx_capable = repeater_capable() || generator_capable();
    ESP_ERROR_CHECK(uart_set_pin(config_.uart_id,
                 tx_capable ? (int)config_.sync_tx_gpio : UART_PIN_NO_CHANGE,
                 (int)config_.sync_rx_gpio,
                 UART_PIN_NO_CHANGE,
                 UART_PIN_NO_CHANGE));

    ESP_ERROR_CHECK(uart_driver_install(config_.uart_id, 256, tx_capable ? 256 : 0, 0, NULL, 0));
    uart_set_rx_full_threshold(config_.uart_id, 1);
    uart_set_rx_timeout(config_.uart_id, 1);
    uart_enable_rx_intr(config_.uart_id);

    // Configure RMT for hardware timestamping if requested.
    if (config_.hw_timestamp_enabled) {
        rmt_rx_channel_config_t rx_cfg = {};
        rx_cfg.clk_src = RMT_CLK_SRC_DEFAULT;
        rx_cfg.resolution_hz = HARP_SYNC_RMT_RESOLUTION_HZ;
        rx_cfg.mem_block_symbols = HARP_SYNC_RMT_SYMBOL_CAPACITY;
        rx_cfg.gpio_num = config_.sync_rx_gpio;
        rx_cfg.flags.invert_in = false;
        rx_cfg.flags.with_dma = false;

        if (rmt_new_rx_channel(&rx_cfg, &rmt_rx_chan_) == ESP_OK) {
            rmt_rx_event_callbacks_t cbs = {};
            cbs.on_recv_done = rmt_rx_done_callback;
            rmt_rx_register_event_callbacks(rmt_rx_chan_, &cbs, NULL);
            rmt_enable(rmt_rx_chan_);
            start_rmt_receive_();
        }
    }

    // Configure TX timer if this board can generate or repeat.
    if (tx_capable) {
        esp_timer_create_args_t timer_args = {};
        timer_args.callback = &HarpSynchronizer::tx_dispatch_isr_;
        timer_args.arg = nullptr;
        timer_args.dispatch_method = ESP_TIMER_ISR;
        timer_args.name = "harp_sync_tx";
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &tx_timer_));

        tx_pin_ready_ = true;
        // Kick off generator mode immediately if it was requested by default.
        on_clock_config_applied_(0, sanitized);
    }
}

HarpSynchronizer::~HarpSynchronizer()
{
    if (tx_timer_) {
        esp_timer_stop(tx_timer_);
        esp_timer_delete(tx_timer_);
    }
    if (config_.hw_timestamp_enabled) {
        gpio_isr_handler_remove(config_.sync_rx_gpio);
    }
    if (rmt_rx_chan_) {
        rmt_disable(rmt_rx_chan_);
        rmt_del_channel(rmt_rx_chan_);
    }
    uart_driver_delete(config_.uart_id);
    self = nullptr;
}

HarpSynchronizer& HarpSynchronizer::init(const Config& config)
{
    static HarpSynchronizer synchronizer(config);
    return synchronizer;
}

void HarpSynchronizer::poll()
{
    uart_rx_callback();
}
// ---------------------------------------------------------------------
// Register interface — HarpCore::regs is the only storage.
// ---------------------------------------------------------------------

void HarpSynchronizer::refresh_timestamp_registers()
{
    HarpCore::set_timestamp_second_raw(timestamp_second());
    HarpCore::set_timestamp_micro_raw(timestamp_micro());
}

bool HarpSynchronizer::is_locked()
{
    return (HarpCore::clock_config_reg() & CLOCK_CFG_LOCK_MASK) != 0;
}

bool HarpSynchronizer::write_core_register(msg_t& msg)
{
    if (self == nullptr) return false;

    // Length/type/address-range are already validated at message reception;
    // only protocol-specific semantics are checked here.
    switch (msg.header.address) {
        case TIMESTAMP_SECOND: {
            uint32_t second = 0;
            memcpy(&second, msg.payload, sizeof(second));
            return set_timestamp_second_reg(second);
        }
        case CLOCK_CONFIG: {
            const uint8_t requested = *((uint8_t*)msg.payload);
            return set_clock_config_reg(requested);
        }
        default:
            return false;
    }
}

bool HarpSynchronizer::set_clock_config_reg(uint8_t requested)
{
    if (self == nullptr) return false;
    const uint8_t old_cfg = HarpCore::clock_config_reg();
    const uint8_t sanitized = self->sanitize_clock_config_(requested);
    HarpCore::set_clock_config_reg(sanitized);
    self->on_clock_config_applied_(old_cfg, sanitized);
    return true;
}

bool HarpSynchronizer::set_timestamp_second_reg(uint32_t second_reg)
{
    if (self == nullptr) return false;
    if (is_locked()) return false;

    const uint64_t curr_harp_us = time_us_64();
    const uint32_t curr_subsecond_us = uint32_t(curr_harp_us % 1'000'000ULL);
    const uint64_t next_harp_us = (uint64_t)second_reg * 1'000'000ULL + curr_subsecond_us;

    self->offset_us_64_ = (uint64_t)esp_timer_get_time() - next_harp_us;

    // A manual timestamp write sets time but should not be treated as an
    // externally locked sync relationship.
    self->has_synced_ = false;
    self->has_last_encoded_sec_ = false;

    return true;
}

void HarpSynchronizer::set_harp_time_us_64(uint64_t harp_time_us)
{
    if (self == nullptr || is_locked()) return;
    self->offset_us_64_ = (uint64_t)esp_timer_get_time() - harp_time_us;
}

uint8_t HarpSynchronizer::sanitize_clock_config_(uint8_t requested) const
{
    uint8_t result = 0;
    result |= capability_bits_;

    if ((requested & CLOCK_CFG_CLK_REP_MASK) && (capability_bits_ & CLOCK_CFG_REP_ABLE_MASK)) {
        result |= CLOCK_CFG_CLK_REP_MASK;
    }
    if ((requested & CLOCK_CFG_CLK_GEN_MASK) && (capability_bits_ & CLOCK_CFG_GEN_ABLE_MASK)) {
        result |= CLOCK_CFG_CLK_GEN_MASK;
    }

    const bool was_locked = is_locked();
    bool next_locked = was_locked;
    if (requested & CLOCK_CFG_LOCK_MASK) {
        next_locked = true;
    } else if (requested & CLOCK_CFG_UNLOCK_MASK) {
        next_locked = false;
    }
    result |= next_locked ? CLOCK_CFG_LOCK_MASK : CLOCK_CFG_UNLOCK_MASK;
    return result;
}

esp_err_t HarpSynchronizer::start_rmt_receive_()
{
    if (rmt_rx_chan_ == nullptr) return ESP_ERR_INVALID_STATE;
    rmt_receive_config_t rx_cfg = {};
    rx_cfg.signal_range_min_ns = HARP_SYNC_RMT_MIN_NS;
    rx_cfg.signal_range_max_ns = HARP_SYNC_RMT_MAX_NS;
    return rmt_receive(rmt_rx_chan_, rmt_symbols_, sizeof(rmt_symbols_), &rx_cfg);
}

void HarpSynchronizer::reset_capture_metadata_()
{
    frame_start_pending_ = false;
    frame_start_system_us_ = 0;
    rmt_frame_done_ = false;
    rmt_frame_valid_ = false;
    rmt_frame_duration_us_ = 0;
}

void HarpSynchronizer::gpio_sync_edge_isr(void* /*arg*/)
{
    if (self == nullptr || !self->config_.hw_timestamp_enabled) return;
    if (self->state_ == WAIT_HEADER_0 && !self->frame_start_pending_) {
        self->frame_start_system_us_ = (uint64_t)esp_timer_get_time();
        self->frame_start_pending_ = true;
    }
}

bool HarpSynchronizer::rmt_rx_done_callback(rmt_channel_handle_t /*channel*/,
                                             const rmt_rx_done_event_data_t* edata,
                                             void* /*user_data*/)
{
    if (self == nullptr || edata == nullptr) return false;

    uint32_t total_us = 0;
    for (size_t i = 0; i < edata->num_symbols; ++i) {
        total_us += edata->received_symbols[i].duration0;
        total_us += edata->received_symbols[i].duration1;
    }
    self->rmt_frame_duration_us_ = total_us;
    self->rmt_frame_done_ = true;

    const uint32_t min_ok = (uint32_t)(HARP_SYNC_PACKET_US - HARP_SYNC_RMT_FRAME_TOL_US);
    const uint32_t max_ok = (uint32_t)(HARP_SYNC_PACKET_US + HARP_SYNC_RMT_FRAME_TOL_US);
    self->rmt_frame_valid_ = (total_us >= min_ok && total_us <= max_ok);

    self->start_rmt_receive_();
    return false;
}

void HarpSynchronizer::uart_rx_callback()
{
    if (self == nullptr) return;

    auto byte_available = [&]() -> bool {
        size_t len = 0;
        uart_get_buffered_data_len(self->config_.uart_id, &len);
        return len > 0;
    };
    auto read_byte = [&]() -> uint8_t {
        uint8_t b = 0;
        uart_read_bytes(self->config_.uart_id, &b, 1, 0);
        return b;
    };

    // Receive path: parse bytes from UART FIFO, state-machine decode, and
    // update the offset register when a valid frame is received.
    while (byte_available() && !self->new_timestamp_) {
        const uint8_t new_byte = read_byte();
        switch (self->state_) {
            case WAIT_HEADER_0:
                if (new_byte == 0xAA) { self->state_ = WAIT_HEADER_1; }
                else { self->reset_capture_metadata_(); self->state_ = WAIT_HEADER_0; }
                ESP_LOGD("HarpSynchronizer", "UART RX: 0x%02X, state=%d", new_byte, self->state_);
                break;
            case WAIT_HEADER_1:
                if (new_byte == 0xAF) { self->state_ = WAIT_SEC_0; }
                else { self->reset_capture_metadata_(); self->state_ = WAIT_HEADER_0; }
                ESP_LOGD("HarpSynchronizer", "UART RX: 0x%02X, state=%d", new_byte, self->state_);
                break;
            case WAIT_SEC_0: self->sync_data_[0] = new_byte; self->state_ = WAIT_SEC_1; ESP_LOGD("HarpSynchronizer", "UART RX: 0x%02X, state=%d", new_byte, self->state_); break;
            case WAIT_SEC_1: self->sync_data_[1] = new_byte; self->state_ = WAIT_SEC_2; ESP_LOGD("HarpSynchronizer", "UART RX: 0x%02X, state=%d", new_byte, self->state_); break;
            case WAIT_SEC_2: self->sync_data_[2] = new_byte; self->state_ = WAIT_SEC_3; ESP_LOGD("HarpSynchronizer", "UART RX: 0x%02X, state=%d", new_byte, self->state_); break;
            case WAIT_SEC_3:
                self->sync_data_[3] = new_byte;
                self->state_ = FRAME_COMPLETE;
                self->new_timestamp_ = true;
                ESP_LOGD("HarpSynchronizer", "UART RX: 0x%02X, state=%d", new_byte, self->state_);
                break;
            case FRAME_COMPLETE: break;
        }
    }

    if (!self->new_timestamp_) return;

    if (is_locked()) {
        self->new_timestamp_ = false;
        self->state_ = WAIT_HEADER_0;
        self->reset_capture_metadata_();
        ESP_LOGD("HarpSynchronizer", "UART RX: frame complete but clock is locked; ignoring");
        return;
    }

    const uint32_t encoded_sec =
        ((uint32_t)self->sync_data_[0]) |
        ((uint32_t)self->sync_data_[1] << 8) |
        ((uint32_t)self->sync_data_[2] << 16) |
        ((uint32_t)self->sync_data_[3] << 24);

    if (self->has_last_encoded_sec_) {
        const uint32_t expected_next = self->last_encoded_sec_ + 1U;
        if (encoded_sec != expected_next) {
            self->has_synced_ = false;
            self->last_encoded_sec_ = encoded_sec;
            self->new_timestamp_ = false;
            self->state_ = WAIT_HEADER_0;
            self->reset_capture_metadata_();
            return;
        }
    }

    uint64_t recv_end_system_us = (uint64_t)esp_timer_get_time();
    if (self->config_.hw_timestamp_enabled && self->frame_start_pending_) {
        uint64_t measured_duration_us = HARP_SYNC_PACKET_US;
        if (self->rmt_frame_done_ && self->rmt_frame_valid_) {
            measured_duration_us = self->rmt_frame_duration_us_;
        }
        // recv_end_system_us is the system time when the last byte of the frame started. 
        // If we have a valid RMT measurement, we can use it to calculate the exact end time of the frame based on when the first byte was detected.
        recv_end_system_us = self->frame_start_system_us_ + measured_duration_us - HARP_SYNC_BYTE_US;
    }

    const uint64_t target_harp_us =
        ((uint64_t)(encoded_sec + 1U) * 1'000'000ULL) - HARP_SYNC_OFFSET_US;

    self->offset_us_64_ = recv_end_system_us - target_harp_us;
    self->has_synced_ = true;
    self->has_last_encoded_sec_ = true;
    self->last_encoded_sec_ = encoded_sec;

    self->new_timestamp_ = false;
    self->state_ = WAIT_HEADER_0;
    self->reset_capture_metadata_();

    // Repeater mode: re-emit the frame we just validated, timed against
    // our own (now re-synced) clock so downstream devices align correctly.
    if (HarpCore::clock_config_reg() & CLOCK_CFG_CLK_REP_MASK) {
        self->arm_dispatch_for_second_(encoded_sec + 1U);
    }
}

// ---------------------------------------------------------------------
// Transmit path: generator + repeater, timer-dispatched UART FIFO write.
// ---------------------------------------------------------------------

void HarpSynchronizer::on_clock_config_applied_(uint8_t /*old_cfg*/, uint8_t new_cfg)
{
    const bool gen_on = (new_cfg & CLOCK_CFG_CLK_GEN_MASK) != 0;

    if (gen_on && !generator_running_) {
        generator_running_ = true;
        // Kick off periodic generation from the next whole second.
        const uint32_t next_second = timestamp_second() + 1U;
        arm_dispatch_for_second_(next_second);
        ESP_LOGD("HarpSynchronizer", "Generator mode enabled; next second=%u", next_second);
    } else if (!gen_on && generator_running_) {
        generator_running_ = false;
        esp_timer_stop(tx_timer_);
        ESP_LOGD("HarpSynchronizer", "Generator mode disabled");
    }
}

void HarpSynchronizer::prepare_tx_packet_(uint32_t second_value)
{
    tx_packet_[2] = (uint8_t)(second_value & 0xFF);
    tx_packet_[3] = (uint8_t)((second_value >> 8) & 0xFF);
    tx_packet_[4] = (uint8_t)((second_value >> 16) & 0xFF);
    tx_packet_[5] = (uint8_t)((second_value >> 24) & 0xFF);
}

void HarpSynchronizer::arm_dispatch_for_second_(uint32_t second_value)
{
    if (!tx_pin_ready_) return;

    prepare_tx_packet_(second_value);
    last_transmitted_sec_ = second_value;   // reused as tx sequence marker here

    const uint64_t last_byte_target_harp_us =
        ((uint64_t)(second_value + 1U) * 1'000'000ULL) - HARP_SYNC_OFFSET_US;
    const uint64_t last_byte_target_system_us = harp_to_system_us_64(last_byte_target_harp_us);
    const uint64_t byte0_target_system_us =
        last_byte_target_system_us - HARP_SYNC_LAST_BYTE_LEAD_US;

    const uint64_t now_us = (uint64_t)esp_timer_get_time();
    const int64_t delay_us = (int64_t)byte0_target_system_us - (int64_t)now_us;

    if (delay_us > 0) {
        esp_timer_start_once(tx_timer_, (uint64_t)delay_us);
    } else {
        // Missed the window for this second: transmitting now would violate the
        // timing contract. Skip this beat entirely and re-target the next
        // second instead.
        arm_dispatch_for_second_(second_value + 1U);
    }
}

void HarpSynchronizer::tx_dispatch_isr_(void* /*arg*/)
{
    if (self == nullptr) return;

    uart_ll_write_txfifo(UART_LL_GET_HW(self->config_.uart_id),
                          self->tx_packet_, HARP_SYNC_PACKET_BYTES);

    if (self->generator_running_) {
        self->arm_dispatch_for_second_(self->last_transmitted_sec_ + 1U);
    }
}