#pragma once

// Power policy (pure logic, native-tested).  Two separate concerns:
//
//  1. Runtime mode (all ESP32 boards): how hard the chip saves power while it
//     works.  Applied by PowerManager through esp_pm and WiFi power save.
//       performance  CPU fixed at 240 MHz, WiFi power save off
//       balanced     CPU 80-240 MHz (frequency scaling), WiFi modem sleep
//       low          balanced + automatic light sleep when every task is idle.
//                    Drivers that must not miss data hold PM locks (TWAI holds
//                    APB max while CAN runs; the serial bus and a connected USB
//                    host hold no-light-sleep), so light sleep only happens
//                    when nothing is listening.
//
//  2. Deep sleep (boards with a VIN wake comparator: ESP32MCPBoard OBD).  A
//     parked car must not be drained, and the dongle must come back when the
//     engine runs or someone uses the car.  Decided once a second by tick():
//       - never on USB power alone (VIN below usbOnlyVin) or with sleep = never;
//       - charging (VIN >= chargingVin, alternator running) keeps it awake;
//       - low battery: VIN < lowBatteryVin for lowBatteryHoldMs -> sleep now,
//         wake only on the comparator (engine start) or the poll timer;
//       - engine off: VIN < chargingVin for idleBeforeSleepMs (wakeGraceMs
//         after a wake that was not a power-on), with no CAN frame for
//         canQuietMs and no MCP request for clientQuietMs -> sleep, waking on
//         the comparator, CAN activity (TCAN1042V standby wake-up pattern on
//         RXD) or the poll timer;
//       - wake-loop guard: a car whose modules keep the CAN bus busy after
//         key-off would wake the dongle again and again.  Each CAN wake that
//         ends in sleep without charging or a client counts; after
//         maxQuietCanWakes in a row CAN wake is not armed until charging or a
//         client is seen.
//     The comparator is armed only while GPIO12 reads high: if it already reads
//     low (comparator says charging, the ADC disagrees) ext1 would fire at once,
//     so the poll timer is used instead.

#include <ArduinoJson.h>
#include <cstdint>

namespace mcp {
namespace power {

enum class Mode : uint8_t { Performance, Balanced, Low };
const char* modeName(Mode m);
bool parseMode(const char* s, Mode& out);

enum class SleepPolicy : uint8_t { Never, Auto };
const char* sleepPolicyName(SleepPolicy p);

enum class WakeCause : uint8_t { PowerOn, Comparator, Can, Timer, Other };
const char* wakeCauseName(WakeCause c);

enum class Reason : uint8_t { None, EngineOff, LowBattery };
const char* reasonName(Reason r);

struct Config {
    Mode        mode              = Mode::Balanced;
    SleepPolicy sleep             = SleepPolicy::Never;
    float       chargingVin       = 13.2f;   // alternator running (ADC-confirmed comparator wake)
    float       lowBatteryVin     = 11.8f;   // ~20 % state of charge on a lead-acid battery at rest
    float       usbOnlyVin        = 5.0f;    // below: no vehicle power, USB only
    uint32_t    idleBeforeSleepMs = 5u * 60u * 1000u;
    uint32_t    wakeGraceMs       = 60u * 1000u;
    uint32_t    canQuietMs        = 60u * 1000u;
    uint32_t    clientQuietMs     = 60u * 1000u;
    uint32_t    lowBatteryHoldMs  = 60u * 1000u;
    uint32_t    pollMs            = 30u * 60u * 1000u;
    uint8_t     maxQuietCanWakes  = 3;

    // Clamp to sane ranges; returns false if anything had to change.
    bool sanitize();
};

// Kept across deep sleep (RTC memory on the device).
struct Retained {
    static constexpr uint32_t MAGIC = 0x50575232u;   // "PWR2"
    uint32_t magic           = 0;
    uint8_t  quietCanWakes   = 0;
    uint8_t  lastReason      = 0;      // Reason of the last sleep
    uint8_t  lastArmCan      = 0;      // the last sleep armed CAN wake
    uint32_t sleeps          = 0;
    uint32_t timerRechecks   = 0;      // timer wakes that went straight back to sleep
    uint32_t canBitrateHint  = 0;      // last detected CAN bitrate, probed first after a wake
    void reset() { *this = Retained(); magic = MAGIC; }
    bool valid() const { return magic == MAGIC; }
};

struct Inputs {
    uint32_t now            = 0;
    float    vin            = 0.0f;    // volts; < usbOnlyVin = USB only
    bool     vinValid       = false;   // at least one VIN sample taken
    bool     wakePinLow     = false;   // GPIO12 comparator output (low = above threshold)
    uint32_t lastCanRxMs    = 0;       // 0 = never
    uint32_t lastClientMs   = 0;       // last MCP request; 0 = never
    bool     usbHost        = false;   // a host is connected to the USB port
};

struct Plan {
    bool     sleep          = false;
    Reason   reason         = Reason::None;
    bool     armComparator  = false;   // ext1 on GPIO12 low
    bool     armCan         = false;   // ext1 on CAN RXD low (wake-up pattern)
    uint32_t timerMs        = 0;       // 0 = no timer wake
};

class Policy {
public:
    explicit Policy(const Config& cfg = Config()) : cfg_(cfg) { cfg_.sanitize(); }

    void setConfig(const Config& cfg) { cfg_ = cfg; cfg_.sanitize(); }
    const Config& config() const { return cfg_; }

    // hasComparator: the board can wake on VIN (OBD).  Deep sleep is only ever
    // planned on such boards.  Call once at boot with the wake cause and the
    // retained state (reset it first if !valid()).
    void begin(bool hasComparator, WakeCause cause, Retained& retained, uint32_t now);

    // Once a second.  Returns the plan; when plan.sleep is set the caller puts
    // the board to sleep (and calls noteSleeping() first).
    Plan tick(const Inputs& in);

    // Book-keeping just before entering deep sleep.
    void noteSleeping(const Plan& p);

    // Timer-wake fast path, run right after the first VIN sample and before
    // WiFi / BLE start (a full boot costs ~1 min at ~0.1 A; this check < 1 s).
    // Returns plan.sleep = true to go straight back to sleep with the same wake
    // sources as before: deep sleep enabled, VIN valid, battery-powered, not
    // charging, comparator high (engine off), no USB host.  Anything else boots
    // normally.  Updates the retained counters when it returns sleep.
    static Plan timerRecheck(const Config& cfg, Retained& r, float vin, bool vinValid,
                             bool wakePinLow, bool usbHost);

    WakeCause wakeCause() const { return cause_; }
    bool      canSleep()  const { return hasComparator_ && cfg_.sleep == SleepPolicy::Auto; }

    // Status for power/status: config, wake cause, timers, last plan.
    void toJson(JsonObject out, const Inputs& in) const;

private:
    uint32_t idleThresholdMs() const;

    Config    cfg_;
    bool      hasComparator_ = false;
    WakeCause cause_         = WakeCause::PowerOn;
    Retained* ret_           = nullptr;
    Retained  ownRet_;
    uint32_t  bootMs_        = 0;
    uint32_t  belowSince_    = 0;     // VIN below chargingVin since (0 = not below)
    uint32_t  lowSince_      = 0;     // VIN below lowBatteryVin since
    bool      sawActivity_   = false; // charging or a client since boot
    Plan      last_;
    const char* holdReason_  = "starting";
};

} // namespace power
} // namespace mcp
