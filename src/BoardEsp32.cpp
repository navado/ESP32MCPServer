#include "BoardEsp32.h"

#if defined(ESP32) && !defined(NATIVE_TEST)

#include <Arduino.h>

namespace mcp {
namespace board {

uint32_t Esp32BoardHal::analogMv(int pin) {
    // eFuse-calibrated millivolts (11 dB attenuation by default), averaged.
    uint32_t sum = 0;
    constexpr int N = 16;
    for (int i = 0; i < N; ++i) sum += analogReadMilliVolts(pin);
    return sum / N;
}

bool Esp32BoardHal::digitalRead(int pin) { return ::digitalRead(pin) == HIGH; }

void Esp32BoardHal::digitalWrite(int pin, bool high) {
    pinMode(pin, OUTPUT);
    ::digitalWrite(pin, high ? HIGH : LOW);
}

void Esp32BoardHal::delayMs(uint32_t ms) { delay(ms); }
uint32_t Esp32BoardHal::uptimeMs() { return millis(); }

void Esp32OpenDrainPins::release(int pin)  { pinMode(pin, INPUT_PULLUP); }
void Esp32OpenDrainPins::driveLow(int pin) {
    ::digitalWrite(pin, LOW);
    pinMode(pin, OUTPUT);
}
bool Esp32OpenDrainPins::read(int pin)       { return ::digitalRead(pin) == HIGH; }
void Esp32OpenDrainPins::delayUs(uint32_t us) { delayMicroseconds(us); }

} // namespace board
} // namespace mcp

#endif
