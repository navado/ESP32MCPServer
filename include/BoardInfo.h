#pragma once

// Runtime board identification and board-level I/O for the ESP32MCPBoard
// family (lab / marine / obd).  One firmware image serves all variants: the
// variant is read from the GPIO2 ADC strap at boot and mapped to the front-end
// capabilities.  Pin numbers, strap values and the VIN divider come from the
// generated header boards/board_esp32mcp_board.h (ESP32MCPBoard/hardware/gen/
// fwheader.py), which BoardInfo.cpp includes.
//
// Pure logic: hardware is reached through IBoardHal / IOpenDrainPins so the
// classification, VIN sequencing, TX-EN filtering and I2C bus recovery are
// unit tested natively (test_board_info).

#include <cstdint>
#include <string>
#include <vector>

namespace mcp {
namespace board {

enum class Variant : uint8_t { Unknown, Lab, Marine, Obd };
const char* variantName(Variant v);

// What the bus termination switch should be for this variant.
enum class TermExpect : uint8_t { Any, Off, On };
const char* termExpectName(TermExpect t);

struct Capabilities {
    bool can        = false;  // CAN transceiver
    bool uart1      = false;  // UART1 (16/17, DE 38) connected to a front end
    bool uart2      = false;  // UART2 (13/14) connected to a front end
    bool rs485      = false;  // lab: full-duplex RS-485/422 on UART1
    bool opto0183   = false;  // marine: opto-isolated NMEA 0183 listener on UART1 RX
    bool talker0183 = false;  // marine: RS-422 NMEA 0183 talker on UART1 TX (DE)
    bool ttl        = false;  // lab: level-shifted TTL UART on UART2
    bool kline      = false;  // obd: K-line transceiver populated on UART2
    bool wake       = false;  // obd: VIN wake comparator on GPIO12
    uint32_t   defaultCanBitrate = 250000;
    TermExpect termination       = TermExpect::Any;
};

// One strap band: a variant, its nominal ADC reading and the accepted range
// [minMv, maxMv).  Bands meet at the midpoints between neighbouring nominal
// values (~637 mV lab|marine, ~1527 mV marine|obd; the Monte Carlo spreads are
// lab 454-552, marine 713-831, obd 2163-2400 mV).  Below the lab band (strap
// missing / shorted) or above the obd band (+300 mV) reads as Unknown.
struct StrapBand {
    Variant  variant;
    uint32_t expectedMv;
    uint32_t minMv;
    uint32_t maxMv;
};

constexpr uint32_t STRAP_OBD_HEADROOM_MV = 300;

// The strap bands from the generated header (lab, marine, obd).
std::vector<StrapBand> strapBands();

// Classify a calibrated ADC reading.  Outside every band -> Unknown.
Variant classifyStrap(uint32_t mv);

// Capabilities of a variant.  Unknown -> safe defaults: CAN (listen-only is
// enforced by the bus layer), UART1 receive only, nothing driven.
Capabilities capabilitiesFor(Variant v);

// VIN in volts from the ADC_VIN reading (divider ratio from the generated header).
float vinFromAdcMv(uint32_t adcMv);

// ---------------------------------------------------------------------------
// OBD sleep / wake policy (pure; deep sleep itself is milestone M2).
// The GPIO12 wake comparator threshold spreads 12.7-14.1 V across tolerances,
// so a comparator wake is confirmed with the ADC: stay awake only while
// VIN >= minVin.  ext1 (GPIO12 low) is armed only while GPIO12 reads HIGH; if
// it already reads LOW (comparator says "charging", ADC disagrees) ext1 would
// fire at once, so a timer wake is used and VIN is polled instead.
// ---------------------------------------------------------------------------
#ifndef BOARD_OBD_WAKE_MIN_VIN
#define BOARD_OBD_WAKE_MIN_VIN 13.2f
#endif

struct SleepDecision {
    bool stayAwake = false;
    bool armExt1   = false;   // when sleeping: ext1 on GPIO12 low, else timer wake
};

SleepDecision obdSleepDecision(bool wakePinLow, float vin,
                               float minVin = BOARD_OBD_WAKE_MIN_VIN);

// Hardware access used by Board.  analogMv() returns a calibrated, averaged
// reading in millivolts.
class IBoardHal {
public:
    virtual ~IBoardHal() = default;
    virtual uint32_t analogMv(int pin)            = 0;
    virtual bool     digitalRead(int pin)         = 0;
    virtual void     digitalWrite(int pin, bool high) = 0;
    virtual void     delayMs(uint32_t ms)         = 0;
    virtual uint32_t uptimeMs()                   = 0;
};

// Board-level state of an ESP32MCPBoard.
class Board {
public:
    explicit Board(IBoardHal& hal) : hal_(hal) {}

    // Read the ID strap and derive variant + capabilities.  Waits until
    // BOARD_STRAP_SETTLE_MS after boot first (high-impedance strap + 100 nF).
    void detect();

    Variant             variant()      const { return variant_; }
    uint32_t            strapMv()      const { return strapMv_; }
    const Capabilities& capabilities() const { return caps_; }

    // VSENSE_EN high, wait for the divider to settle, sample, VSENSE_EN low.
    // Blocks for BOARD_VIN_SETTLE_MS: call from a slow, non-MCP task.
    float sampleVin();
    float lastVin() const { return vin_; }

    // Raw switch reads (both are pulled up and grounded by SW3 when ON).
    bool txEnableSwitchOn();
    bool terminationOn();

    // Qwiic 3V3 load switch.  Also powers the I2C and QWIIC_INT pull-ups.
    void setQwiicPower(bool on);
    bool qwiicPower() const { return qwiicOn_; }

    // Warnings about switch settings / bus health that look wrong for the
    // detected variant.  canErrorCounter = max(TEC, REC); canBusOff.
    std::vector<std::string> warnings(bool termOn, bool txOn,
                                      uint32_t canErrorCounter, bool canBusOff) const;

private:
    IBoardHal&   hal_;
    Variant      variant_ = Variant::Unknown;
    uint32_t     strapMv_ = 0;
    Capabilities caps_    = capabilitiesFor(Variant::Unknown);
    float        vin_     = 0.0f;
    bool         qwiicOn_ = false;
};

// ---------------------------------------------------------------------------
// I2C bus recovery (NXP UM10204 3.1.16): release both lines, clock SCL nine
// times so a slave stuck mid-byte shifts out and releases SDA, then send a
// STOP.  Lines are driven open-drain: release() = high via pull-up.
// ---------------------------------------------------------------------------
class IOpenDrainPins {
public:
    virtual ~IOpenDrainPins() = default;
    virtual void release(int pin)  = 0;
    virtual void driveLow(int pin) = 0;
    virtual bool read(int pin)     = 0;
    virtual void delayUs(uint32_t us) = 0;
};

struct I2CRecovery {
    bool sdaStuckBefore = false;  // SDA read low before the clocks
    bool sclStuck       = false;  // SCL never went high (held by a device / no pull-up)
    int  clocks         = 0;
    bool busFree        = false;  // SDA and SCL high after the STOP
};

I2CRecovery recoverI2CBus(IOpenDrainPins& pins, int sda, int scl, uint32_t halfPeriodUs = 5);

} // namespace board
} // namespace mcp
