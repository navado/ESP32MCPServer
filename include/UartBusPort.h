#pragma once

// ESP32 UART driver for SerialBus (UART1 by default).  ESP32 builds only.

#include "SerialBus.h"

#if defined(ESP32) && !defined(NATIVE_TEST)

#include <HardwareSerial.h>
#include <string>

namespace mcp {

class UartBusPort : public serial::ISerialDriver {
public:
    // dePin: RS-485/422 driver enable (HIGH = drive), -1 = none.  With
    // setDropEcho(true) (lab: the THVD1452 receiver is always enabled, so in
    // half-duplex every byte sent comes back) what arrives while DE is asserted
    // is discarded.  Bytes already buffered before the write are kept.
    UartBusPort(HardwareSerial& port, int uartNum, int rxPin, int txPin, int dePin = -1)
        : port_(port), uartNum_(uartNum), rx_(rxPin), tx_(txPin), de_(dePin) {}

    bool begin(const serial::Config& cfg) override;
    void end() override;

    bool   available() override;
    int    read() override;
    size_t readBytes(char* buf, size_t len) override;   // never blocks
    void   flush() override;
    size_t write(const char* data, size_t len) override;
    void     setDropEcho(bool on) { dropEcho_ = on; }
    uint32_t echoDropped() const { return echoDropped_; }

private:
    HardwareSerial& port_;
    int  uartNum_, rx_, tx_, de_;
    uint32_t baud_ = 4800;
    uint32_t echoDropped_ = 0;
    bool     dropEcho_ = false;
    std::string held_;            // received before a write, served first
    bool started_ = false;
};

} // namespace mcp

#endif
