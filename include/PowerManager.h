#pragma once

// ESP32 power management: applies the runtime mode (esp_pm frequency scaling,
// automatic light sleep, WiFi modem sleep), holds no-light-sleep locks while a
// USB host or the serial bus needs the chip awake, runs the deep-sleep policy
// (PowerPolicy) on boards with a VIN wake comparator and puts the board to
// sleep.  Configuration is persisted in NVS "power".  ESP32 builds only.
//
// Threading: begin() from setup(); service() once a second from ONE task (the
// Arduino loop task).  setConfig() / statusJson() may be called from the MCP
// task: they take the manager's mutex.

#include "PowerPolicy.h"

#if defined(ESP32) && !defined(NATIVE_TEST)

#include <ArduinoJson.h>
#include <functional>
#include <mutex>
#include <string>

namespace mcp {

class PowerManager {
public:
    struct Hooks {
        std::function<bool(float&)> vin;          // false = no sample yet
        std::function<bool()>      wakePinLow;    // comparator output (OBD)
        std::function<uint32_t()>  lastCanRxMs;
        std::function<uint32_t()>  lastClientMs;
        std::function<bool()>      serialRunning; // UART bus receiving: no light sleep
        std::function<void()>      beforeSleep;   // save state, blank LEDs, log
    };

    // hasComparator: deep sleep is possible (wakePin = comparator, canRxPin =
    // CAN RXD, both RTC GPIOs).  Reads the wake cause and the NVS config and
    // applies the runtime mode.
    void begin(bool hasComparator, int wakePin, int canRxPin, Hooks hooks);

    // Call right after the first VIN sample, before WiFi / BLE / the buses
    // start, on a board that can deep-sleep.  After a timer wake with nothing
    // changed (engine off, battery-powered, no USB host) it goes straight back
    // to sleep and does not return; otherwise it returns at once.
    static void timerWakeRecheck(int wakePin, int canRxPin, float vin, bool wakePinLow);

    void service();

    power::WakeCause wakeCause() const { return policy_.wakeCause(); }

    // Last CAN bitrate detected before a deep sleep (0 = none).
    uint32_t canBitrateHint() const;
    void     setCanBitrateHint(uint32_t bitrate);

    power::Config config() const;
    // Persist and apply.  Values out of range are clamped (see Config::sanitize).
    void setConfig(const power::Config& cfg);

    void statusJson(JsonObject out);
    // Stable subset for system/features (no timers: that resource is diffed).
    void featuresJson(JsonObject out);

    bool pmSupported() const;

private:
    void applyModeLocked();
    void updateLocksLocked(bool usbHost, bool serial);
    power::Inputs inputs();
    [[noreturn]] void enterDeepSleep(const power::Plan& plan);
    void saveConfigLocked();

    mutable std::mutex mu_;
    power::Policy policy_;
    Hooks    hooks_;
    bool     hasComparator_ = false;
    int      wakePin_  = -1;
    int      canRxPin_ = -1;
    void*    usbLock_    = nullptr;   // esp_pm_lock_handle_t
    void*    serialLock_ = nullptr;
    bool     usbHeld_    = false;
    bool     serialHeld_ = false;
    bool     pmOk_       = false;
    power::Inputs lastIn_;
};

} // namespace mcp

#endif
