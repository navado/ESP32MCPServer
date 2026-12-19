#include "BoardInfo.h"

// Generated from the circuit (ESP32MCPBoard/hardware/gen/fwheader.py).  Only
// this file includes it directly, so its BOARD_* pin macros never clash with
// another board's header.
#include "boards/board_esp32mcp_board.h"

#include <cstdio>

namespace mcp {
namespace board {

const char* variantName(Variant v) {
    switch (v) {
        case Variant::Lab:    return BOARD_STRAP_LAB_NAME;
        case Variant::Marine: return BOARD_STRAP_MARINE_NAME;
        case Variant::Obd:    return BOARD_STRAP_OBD_NAME;
        default:              return "unknown";
    }
}

const char* termExpectName(TermExpect t) {
    switch (t) {
        case TermExpect::Off: return "off";
        case TermExpect::On:  return "on";
        default:              return "any";
    }
}

std::vector<StrapBand> strapBands() {
    constexpr uint32_t lab = BOARD_STRAP_LAB_MV, marine = BOARD_STRAP_MARINE_MV,
                       obd = BOARD_STRAP_OBD_MV;
    static_assert(lab < marine && marine < obd, "strap values must ascend lab < marine < obd");
    constexpr uint32_t t1 = (lab + marine) / 2;
    constexpr uint32_t t2 = (marine + obd) / 2;
    constexpr uint32_t low = 2 * lab > t1 ? 2 * lab - t1 : 0;   // symmetric about lab
    return {StrapBand{Variant::Lab,    lab,    low, t1},
            StrapBand{Variant::Marine, marine, t1,  t2},
            StrapBand{Variant::Obd,    obd,    t2,  obd + STRAP_OBD_HEADROOM_MV}};
}

Variant classifyStrap(uint32_t mv) {
    for (const auto& b : strapBands()) {
        if (mv >= b.minMv && mv < b.maxMv) return b.variant;
    }
    return Variant::Unknown;
}

SleepDecision obdSleepDecision(bool wakePinLow, float vin, float minVin) {
    SleepDecision d;
    d.stayAwake = vin >= minVin;
    d.armExt1   = !wakePinLow;
    return d;
}

Capabilities capabilitiesFor(Variant v) {
    Capabilities c;
    switch (v) {
        case Variant::Lab:
            c.can        = BOARD_CAP_CAN_LAB;
            c.uart1      = BOARD_UART1_RX_ON_LAB;
            c.uart2      = BOARD_UART2_RX_ON_LAB;
            c.rs485      = BOARD_CAP_RS485_LAB;
            c.opto0183   = BOARD_CAP_OPTO0183_LAB;
            c.talker0183 = BOARD_CAP_TALKER0183_LAB;
            c.ttl        = BOARD_CAP_TTL_LAB;
            c.kline      = BOARD_CAP_KLINE_LAB;
            c.wake       = BOARD_CAP_WAKE_LAB;
            c.defaultCanBitrate = 500000;          // bench default; set per bus
            c.termination       = TermExpect::Any;
            break;
        case Variant::Marine:
            c.can        = BOARD_CAP_CAN_MARINE;
            c.uart1      = BOARD_UART1_RX_ON_MARINE;
            c.uart2      = BOARD_UART2_RX_ON_MARINE;
            c.rs485      = BOARD_CAP_RS485_MARINE;
            c.opto0183   = BOARD_CAP_OPTO0183_MARINE;
            c.talker0183 = BOARD_CAP_TALKER0183_MARINE;
            c.ttl        = BOARD_CAP_TTL_MARINE;
            c.kline      = BOARD_CAP_KLINE_MARINE;
            c.wake       = BOARD_CAP_WAKE_MARINE;
            c.defaultCanBitrate = 250000;          // NMEA 2000
            c.termination       = TermExpect::Off; // backbone is terminated at its ends
            break;
        case Variant::Obd:
            c.can        = BOARD_CAP_CAN_OBD;
            c.uart1      = BOARD_UART1_RX_ON_OBD;
            c.uart2      = BOARD_UART2_RX_ON_OBD;
            c.rs485      = BOARD_CAP_RS485_OBD;
            c.opto0183   = BOARD_CAP_OPTO0183_OBD;
            c.talker0183 = BOARD_CAP_TALKER0183_OBD;
            c.ttl        = BOARD_CAP_TTL_OBD;
            c.kline      = BOARD_CAP_KLINE_OBD;
            c.wake       = BOARD_CAP_WAKE_OBD;
            c.defaultCanBitrate = 500000;          // ISO 15765-4 high-speed
            c.termination       = TermExpect::Off; // vehicle bus is already terminated
            break;
        default:
            // Unknown strap: CAN receive (forced listen-only by the bus
            // layer's default) and UART1 receive only.  Nothing is driven.
            c.can   = true;
            c.uart1 = true;
            c.defaultCanBitrate = 250000;
            c.termination       = TermExpect::Any;
            break;
    }
    return c;
}

float vinFromAdcMv(uint32_t adcMv) {
    return static_cast<float>(adcMv) * BOARD_VIN_DIV_RATIO / 1000.0f;
}

void Board::detect() {
    while (hal_.uptimeMs() < BOARD_STRAP_SETTLE_MS) hal_.delayMs(1);
    strapMv_ = hal_.analogMv(BOARD_PIN_ADC_ID);
    variant_ = classifyStrap(strapMv_);
    caps_    = capabilitiesFor(variant_);
}

float Board::sampleVin() {
    hal_.digitalWrite(BOARD_PIN_VSENSE_EN, true);
    hal_.delayMs(BOARD_VIN_SETTLE_MS);
    const uint32_t mv = hal_.analogMv(BOARD_PIN_ADC_VIN);
    hal_.digitalWrite(BOARD_PIN_VSENSE_EN, false);
    vin_ = vinFromAdcMv(mv);
    return vin_;
}

bool Board::txEnableSwitchOn() { return !hal_.digitalRead(BOARD_PIN_TXEN_SENSE); }
bool Board::terminationOn()    { return !hal_.digitalRead(BOARD_PIN_TERM_SENSE); }

void Board::setQwiicPower(bool on) {
    hal_.digitalWrite(BOARD_PIN_QWIIC_EN, on);
    qwiicOn_ = on;
}

std::vector<std::string> Board::warnings(bool termOn, bool txOn,
                                         uint32_t canErrorCounter, bool canBusOff) const {
    std::vector<std::string> w;
    char buf[160];
    if (variant_ == Variant::Unknown) {
        std::snprintf(buf, sizeof(buf),
                      "board ID strap reads %u mV, outside every variant band: running with "
                      "safe defaults (CAN listen-only, UART1 receive only)", (unsigned)strapMv_);
        w.emplace_back(buf);
    }
    if (termOn && caps_.termination == TermExpect::Off) {
        std::snprintf(buf, sizeof(buf),
                      "CAN termination (SW3 3+4) is ON on the %s variant: the bus is normally "
                      "terminated at its ends already", variantName(variant_));
        w.emplace_back(buf);
    }
    if (txOn && variant_ == Variant::Unknown) {
        w.emplace_back("TX-EN (SW3 1+2) is ON but the variant is unknown");
    }
    if (canBusOff) {
        w.emplace_back("CAN controller is bus-off: check bitrate, termination and SW3 positions 1+2 "
                       "(both ON or both OFF)");
    } else if (canErrorCounter >= 96) {
        std::snprintf(buf, sizeof(buf),
                      "CAN error counter at %u (warning level 96): wrong bitrate or termination?",
                      (unsigned)canErrorCounter);
        w.emplace_back(buf);
    }
    return w;
}

I2CRecovery recoverI2CBus(IOpenDrainPins& pins, int sda, int scl, uint32_t halfPeriodUs) {
    I2CRecovery r;
    pins.release(sda);
    pins.release(scl);
    pins.delayUs(halfPeriodUs);
    r.sdaStuckBefore = !pins.read(sda);

    // Wait for SCL to rise, allowing for clock stretching (up to ~1 ms).
    auto sclHigh = [&]() {
        for (int i = 0; i < 100; ++i) {
            if (pins.read(scl)) return true;
            pins.delayUs(10);
        }
        return false;
    };

    if (!sclHigh()) {
        r.sclStuck = true;
        return r;
    }
    for (int i = 0; i < 9; ++i) {
        pins.driveLow(scl);
        pins.delayUs(halfPeriodUs);
        pins.release(scl);
        pins.delayUs(halfPeriodUs);
        ++r.clocks;
        if (!sclHigh()) { r.sclStuck = true; return r; }
    }
    // STOP: SDA low while SCL is low, raise SCL, then raise SDA.
    pins.driveLow(scl);
    pins.delayUs(halfPeriodUs);
    pins.driveLow(sda);
    pins.delayUs(halfPeriodUs);
    pins.release(scl);
    pins.delayUs(halfPeriodUs);
    pins.release(sda);
    pins.delayUs(halfPeriodUs);
    r.busFree = pins.read(sda) && pins.read(scl);
    return r;
}

} // namespace board
} // namespace mcp
