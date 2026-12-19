#include "TwaiCanPort.h"

#if defined(ESP32) && !defined(NATIVE_TEST)

#include <Arduino.h>
#include <driver/gpio.h>
#include <driver/twai.h>

namespace mcp {

static twai_timing_config_t timingFor(uint32_t bitrate) {
    switch (bitrate) {
        case 125000:  { twai_timing_config_t t = TWAI_TIMING_CONFIG_125KBITS(); return t; }
        case 500000:  { twai_timing_config_t t = TWAI_TIMING_CONFIG_500KBITS(); return t; }
        case 1000000: { twai_timing_config_t t = TWAI_TIMING_CONFIG_1MBITS();   return t; }
        case 250000:
        default:      { twai_timing_config_t t = TWAI_TIMING_CONFIG_250KBITS(); return t; }
    }
}

static constexpr uint32_t kAlerts =
    TWAI_ALERT_RX_DATA | TWAI_ALERT_BUS_OFF | TWAI_ALERT_BUS_RECOVERED |
    TWAI_ALERT_ERR_PASS | TWAI_ALERT_BUS_ERROR | TWAI_ALERT_RX_QUEUE_FULL |
    TWAI_ALERT_ERR_ACTIVE | TWAI_ALERT_ABOVE_ERR_WARN | TWAI_ALERT_RX_FIFO_OVERRUN;

bool TwaiCanPort::start(const can::Config& cfg, can::Mode mode) {
    if (installed_) stop();
    if (stb_ >= 0) {
        // TCAN1042 STB: HIGH = standby (no RXD either).  LOW in listen-only too.
        pinMode(stb_, OUTPUT);
        digitalWrite(stb_, LOW);
    }
    twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT(
        static_cast<gpio_num_t>(tx_), static_cast<gpio_num_t>(rx_),
        mode == can::Mode::Normal ? TWAI_MODE_NORMAL : TWAI_MODE_LISTEN_ONLY);
    g.rx_queue_len   = 64;
    g.tx_queue_len   = 8;
    g.alerts_enabled = kAlerts;
    const twai_timing_config_t t = timingFor(cfg.bitrate);
    const twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();
    esp_err_t err = twai_driver_install(&g, &t, &f);
    if (err != ESP_OK) {
        log_e("[CAN] twai_driver_install failed: %s", esp_err_to_name(err));
        return false;
    }
    // No transceiver attached: keep RX recessive instead of floating.
    gpio_pullup_en(static_cast<gpio_num_t>(rx_));
    err = twai_start();
    if (err != ESP_OK) {
        log_e("[CAN] twai_start failed: %s", esp_err_to_name(err));
        twai_driver_uninstall();
        return false;
    }
    installed_ = true;
    log_i("[CAN] started %u bit/s, %s", (unsigned)cfg.bitrate, can::modeName(mode));
    return true;
}

void TwaiCanPort::stop() {
    if (!installed_) return;
    installed_ = false;
    twai_stop();               // fails harmlessly when bus-off / already stopped
    twai_driver_uninstall();
}

uint32_t TwaiCanPort::waitEvents(uint32_t timeoutMs) {
    if (!installed_) {
        vTaskDelay(pdMS_TO_TICKS(timeoutMs ? timeoutMs : 1));
        return 0;
    }
    uint32_t alerts = 0;
    if (twai_read_alerts(&alerts, pdMS_TO_TICKS(timeoutMs)) != ESP_OK) return 0;
    uint32_t ev = 0;
    if (alerts & TWAI_ALERT_RX_DATA)        ev |= can::EV_RX;
    if (alerts & TWAI_ALERT_BUS_OFF)        ev |= can::EV_BUS_OFF;
    if (alerts & TWAI_ALERT_BUS_RECOVERED)  ev |= can::EV_RECOVERED;
    if (alerts & TWAI_ALERT_ERR_PASS)       ev |= can::EV_ERR_PASSIVE;
    if (alerts & TWAI_ALERT_BUS_ERROR)      ev |= can::EV_BUS_ERROR;
    if (alerts & (TWAI_ALERT_RX_QUEUE_FULL | TWAI_ALERT_RX_FIFO_OVERRUN)) ev |= can::EV_RX_QUEUE_FULL;
    if (alerts & TWAI_ALERT_ERR_ACTIVE)     ev |= can::EV_ERR_ACTIVE;
    if (alerts & TWAI_ALERT_ABOVE_ERR_WARN) ev |= can::EV_ERR_WARNING;
    // Rate-limited log of state changes (a bad bitrate raises bus errors per frame).
    const uint32_t interesting = can::EV_BUS_OFF | can::EV_RECOVERED | can::EV_ERR_PASSIVE |
                                 can::EV_RX_QUEUE_FULL | can::EV_ERR_WARNING;
    if ((ev & interesting) && millis() - lastLogMs_ > 2000) {
        lastLogMs_ = millis();
        log_w("[CAN] alerts 0x%05x", (unsigned)alerts);
    }
    return ev;
}

bool TwaiCanPort::initiateRecovery() {
    return installed_ && twai_initiate_recovery() == ESP_OK;
}

bool TwaiCanPort::restartAfterRecovery() {
    return installed_ && twai_start() == ESP_OK;
}

can::DriverStatus TwaiCanPort::driverStatus() {
    can::DriverStatus s;
    if (!installed_) return s;
    twai_status_info_t i;
    if (twai_get_status_info(&i) != ESP_OK) return s;
    switch (i.state) {
        case TWAI_STATE_RUNNING:    s.state = can::DriverState::Running;    break;
        case TWAI_STATE_BUS_OFF:    s.state = can::DriverState::BusOff;     break;
        case TWAI_STATE_RECOVERING: s.state = can::DriverState::Recovering; break;
        default:                    s.state = can::DriverState::Stopped;    break;
    }
    s.txErrors  = i.tx_error_counter;
    s.rxErrors  = i.rx_error_counter;
    s.txFailed  = i.tx_failed_count;
    s.rxMissed  = i.rx_missed_count;
    s.rxOverrun = i.rx_overrun_count;
    s.arbLost   = i.arb_lost_count;
    s.busErrors = i.bus_error_count;
    return s;
}

bool TwaiCanPort::receive(CANFrameRaw& frame, uint32_t timeoutMs) {
    if (!installed_) return false;
    twai_message_t m;
    if (twai_receive(&m, pdMS_TO_TICKS(timeoutMs)) != ESP_OK) return false;
    frame.id       = m.identifier;
    frame.extended = m.extd;
    frame.rtr      = m.rtr;
    frame.dlc      = m.data_length_code > 8 ? 8 : m.data_length_code;
    for (int i = 0; i < 8; ++i) frame.data[i] = i < frame.dlc ? m.data[i] : 0;
    return true;
}

bool TwaiCanPort::send(const CANFrameRaw& frame) {
    if (!installed_) return false;
    twai_message_t m = {};
    m.identifier       = frame.id;
    m.extd             = frame.extended ? 1 : 0;
    m.rtr              = frame.rtr ? 1 : 0;
    m.data_length_code = frame.dlc > 8 ? 8 : frame.dlc;
    for (int i = 0; i < m.data_length_code; ++i) m.data[i] = frame.data[i];
    return twai_transmit(&m, pdMS_TO_TICKS(20)) == ESP_OK;
}

} // namespace mcp

#endif
