#pragma once

// ESP32 implementations of the BoardInfo hardware interfaces.  ESP32 builds only.
//
//   Esp32BoardHal       calibrated ADC (analogReadMilliVolts, averaged), GPIO
//   Esp32OpenDrainPins  open-drain bit-banging for I2C bus recovery

#include "BoardInfo.h"

#if defined(ESP32) && !defined(NATIVE_TEST)

namespace mcp {
namespace board {

class Esp32BoardHal : public IBoardHal {
public:
    uint32_t analogMv(int pin) override;
    bool     digitalRead(int pin) override;
    void     digitalWrite(int pin, bool high) override;
    void     delayMs(uint32_t ms) override;
    uint32_t uptimeMs() override;
};

class Esp32OpenDrainPins : public IOpenDrainPins {
public:
    void release(int pin) override;    // input with the internal pull-up as a fallback
    void driveLow(int pin) override;
    bool read(int pin) override;
    void delayUs(uint32_t us) override;
};

} // namespace board
} // namespace mcp

#endif
