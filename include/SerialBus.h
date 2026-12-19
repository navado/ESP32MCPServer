#pragma once

// Serial bus service (M0): reads a line-based bus (NMEA 0183 by default) from
// UART1, assembles lines, feeds NMEA sentences to a sink (BusHistory on the
// device) and captures live lines for buses/serial/read.
//
// Threading mirrors CanBus: one task calls service(); configuration changes
// are queued with requestConfig() and applied by that task.
//
// Pure logic: the UART is reached through ISerialDriver (UartBusPort on
// ESP32, a mock in test_serial_bus).

#include "BusReader.h"
#include <ArduinoJson.h>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace mcp {
namespace serial {

bool validBaud(uint32_t baud);   // 1200 .. 921600

struct Config {
    uint32_t baud     = 4800;    // NMEA 0183 default (IEC 61162-1)
    bool     invertRx = false;   // RX polarity; default: idle-high (TI A-high-at-idle convention)
    bool     invertTx = false;   // TX polarity, separate from RX
};

class ISerialDriver : public IBusPort {
public:
    virtual bool begin(const Config& cfg) = 0;
    virtual void end() = 0;
    // Transmit and wait until sent.  A driver with a direction (DE) pin asserts
    // it for the transfer and discards what the always-enabled receiver echoes
    // back (half-duplex RS-485).  Returns bytes written.
    virtual size_t write(const char* data, size_t len) = 0;
};

struct Status {
    bool     running     = false;
    bool     available   = true;   // UART connected to a front end on this board
    Config   config;
    uint32_t bytes       = 0;
    uint32_t lines       = 0;      // complete lines received
    uint32_t nmeaLines   = 0;      // lines starting with '$' or '!' (fed to history)
    uint32_t otherLines  = 0;      // other lines (captured, not stored in history)
    uint32_t overlong    = 0;      // lines cut at MAX_LINE
    uint32_t txBytes     = 0;

    void toJson(JsonObject out, bool live) const;
};

class SerialBus {
public:
    using Sink = std::function<void(const std::string&)>;

    static constexpr size_t MAX_LINE    = 120;   // NMEA max is 82 incl. CRLF
    static constexpr size_t CAPTURE_MAX = 200;

    explicit SerialBus(ISerialDriver& drv) : drv_(drv) {}

    void setSink(Sink s) { sink_ = std::move(s); }

    // Mark the port as not connected on this board (OBD variant): service()
    // never starts it.
    void setAvailable(bool a);

    bool   requestConfig(const Config& cfg);
    Config config() const;

    // Apply pending config, then read everything the driver has buffered.
    void service();

    Status status() const;

    bool beginCapture(size_t maxLines);
    std::vector<std::string> endCapture();

    // Transmit (any task).  Serialized with service()'s reads so the driver
    // can discard its own echo.  False when not running.
    bool write(const std::string& data);

    // Feed bytes directly (used by service(); public for tests).
    void feed(const char* data, size_t len);

private:
    void lineComplete();

    ISerialDriver& drv_;
    Sink           sink_;

    std::mutex         ioMu_;   // driver reads vs writes
    mutable std::mutex mu_;     // state
    Config  config_;
    Config  pending_;
    bool    hasPending_ = true;
    bool    running_    = false;
    bool    available_  = true;
    bool    truncating_ = false;
    std::string line_;
    Status  stats_;

    bool                     capturing_ = false;
    size_t                   captureMax_ = 0;
    std::vector<std::string> capture_;
};

// Build a BusReadResult from captured lines (raw or parsed NMEA 0183).
BusReadResult linesToResult(const std::vector<std::string>& lines, ParseMode mode,
                            uint32_t durationMs);

} // namespace serial
} // namespace mcp
