#pragma once

// CAN bus service (M0): owns a CAN controller driver, feeds received frames
// to a sink (CANParser -> BusHistory on the device), recovers from bus-off
// with back-off, enforces listen-only by default and the hardware TX gate,
// and captures live frames for buses/can/read.
//
// Threading: ONE task calls service() in a loop; it is the only caller of the
// driver's start/stop/waitEvents/receive/recovery methods.  Configuration
// changes from other tasks go through requestConfig() and are applied by the
// service task.  send(), status(), beginCapture()/endCapture() may be called
// from any task.
//
// Pure logic: hardware is reached through ICanDriver (TwaiCanPort on ESP32,
// a mock in test_can_bus).

#include "BusReader.h"
#include "CANParser.h"
#include <ArduinoJson.h>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace mcp {
class BusHistory;
namespace can {

enum class Mode : uint8_t { ListenOnly, Normal };
const char* modeName(Mode m);

enum class DriverState : uint8_t { Stopped, Running, BusOff, Recovering };
const char* driverStateName(DriverState s);

bool validBitrate(uint32_t bitrate);   // 125k, 250k, 500k, 1M

struct Config {
    uint32_t bitrate     = 250000;  // fixed rate; with autoBitrate, the probed rate once detected
    bool     autoBitrate = false;   // detect the rate by listening (see CanBus, bitrate detection)
    bool     listenOnly  = true;    // requested mode; the TX gate can force listen-only
};

// Bitrate detection state (Config::autoBitrate).
enum class Detect : uint8_t { Off, Probing, Detected, Failed };
const char* detectName(Detect d);

struct DriverStatus {
    DriverState state        = DriverState::Stopped;
    uint32_t    txErrors     = 0;   // TEC
    uint32_t    rxErrors     = 0;   // REC
    uint32_t    txFailed     = 0;
    uint32_t    rxMissed     = 0;   // RX queue full
    uint32_t    rxOverrun    = 0;   // RX FIFO overrun
    uint32_t    arbLost      = 0;
    uint32_t    busErrors    = 0;
};

// Event bits returned by ICanDriver::waitEvents().
enum Event : uint32_t {
    EV_RX            = 1u << 0,
    EV_BUS_OFF       = 1u << 1,
    EV_RECOVERED     = 1u << 2,
    EV_ERR_PASSIVE   = 1u << 3,
    EV_BUS_ERROR     = 1u << 4,
    EV_RX_QUEUE_FULL = 1u << 5,
    EV_ERR_ACTIVE    = 1u << 6,
    EV_ERR_WARNING   = 1u << 7,
};

class ICanDriver : public ICANPort {
public:
    // Install and start the controller.  False on failure (bad pins, ...).
    virtual bool start(const Config& cfg, Mode mode) = 0;
    // Stop and uninstall.  Safe when not started.
    virtual void stop() = 0;
    // Block up to timeoutMs for controller events; returns Event bits.
    virtual uint32_t waitEvents(uint32_t timeoutMs) = 0;
    // Begin bus-off recovery (128 x 11 recessive bits).
    virtual bool initiateRecovery() = 0;
    // Restart after EV_RECOVERED (the controller is stopped after recovery).
    virtual bool restartAfterRecovery() = 0;
    virtual DriverStatus driverStatus() = 0;
};

enum class SendError : uint8_t {
    None,
    NotRunning,
    TxDisabledByHardware,   // SW3 TX-EN is OFF
    ListenOnly,             // requested listen-only (buses/can/config)
    BusOff,
    TxFailed,               // TX queue full / driver error
    InvalidFrame,
    BitrateUnknown,         // auto bitrate not detected yet (probing or failed)
};
const char* sendErrorName(SendError e);

// JSON-RPC error envelope for a failed send (structured, see README).
std::string sendErrorJson(uint32_t id, SendError e, uint32_t retryAfterMs = 0);

struct Status {
    bool         running       = false;
    bool         startFailed   = false;
    Config       config;                 // requested
    Mode         mode          = Mode::ListenOnly;   // effective
    bool         hasTxGate     = false;  // a hardware TX-EN sense exists
    bool         txGateOn      = true;   // TX-EN state (true when no gate)
    DriverStatus driver;
    uint32_t     busOffCount   = 0;
    uint32_t     recoveries    = 0;
    uint32_t     rxFrames      = 0;
    uint32_t     txFrames      = 0;
    uint32_t     nextRecoveryMs = 0;     // >0 while a recovery is scheduled
    uint32_t     activeBitrate = 0;      // rate the controller runs at now (0 = stopped)
    Detect       detect        = Detect::Off;
    uint32_t     probeBitrate  = 0;      // rate under test while probing
    uint32_t     probeLeftMs   = 0;      // time left in the current probe window
    uint32_t     probeTotalLeftMs = 0;   // this window plus the rates still to try
    uint32_t     nextProbeMs   = 0;      // after a failed detection: time to the next attempt

    // True when frames can be trusted: a fixed rate, or an auto rate that was detected.
    bool bitrateKnown() const { return detect == Detect::Off || detect == Detect::Detected; }

    bool busOff() const { return driver.state == DriverState::BusOff ||
                                 driver.state == DriverState::Recovering; }
    // Coarse error state from the counters (ISO 11898-1).
    const char* errorState() const;

    // live = include counters that change all the time (frame counts, TEC/REC)
    void toJson(JsonObject out, bool live) const;
};

class CanBus {
public:
    using Clock    = std::function<uint32_t()>;
    using Sink     = std::function<void(const CANFrame&)>;
    using TxGate   = std::function<bool()>;   // raw switch read: true = TX-EN ON

    static constexpr uint32_t RECOVERY_BACKOFF_MIN_MS = 100;
    static constexpr uint32_t RECOVERY_BACKOFF_MAX_MS = 10000;
    static constexpr uint32_t RECOVERY_STABLE_MS      = 30000;  // resets the back-off
    static constexpr size_t   CAPTURE_MAX             = 500;
    static constexpr uint8_t  TX_GATE_ON_SAMPLES      = 3;      // debounce OFF -> ON

    // Bitrate detection: listen (listen-only, never ACKs or transmits) at each rate in
    // PROBE_RATES for PROBE_WINDOW_MS and keep the first that receives at least
    // PROBE_MIN_FRAMES valid frames with fewer bus errors than frames.  A wrong rate shows up
    // as bus errors and no valid frames.  If no rate qualifies the controller stays in
    // listen-only at the highest rate, every caller is told to configure the rate, and the
    // probe repeats every PROBE_RETRY_MS (the bus may simply have been idle).
    static constexpr uint32_t PROBE_RATES[]           = {250000, 500000, 1000000};
    static constexpr size_t   PROBE_RATE_COUNT        = 3;
    static constexpr uint32_t PROBE_WINDOW_MS         = 2000;
    static constexpr uint32_t PROBE_MIN_FRAMES        = 3;
    static constexpr uint32_t PROBE_RETRY_MS          = 60000;
    static constexpr size_t   PROBE_KEEP_FRAMES       = 64;     // replayed to the sink on success

    CanBus(ICanDriver& drv, Clock clock);

    void setSink(Sink s)     { sink_ = std::move(s); }
    // Hardware TX gate, sampled by every service() call.  OFF takes effect on
    // the first OFF sample; ON needs TX_GATE_ON_SAMPLES consecutive ON samples.
    // Not set = no hardware gate (DevKitC builds).
    void setTxGate(TxGate g);

    // Queue a configuration; applied (driver restarted) by the next service().
    // Returns false for an invalid bitrate (ignored when autoBitrate is set).
    bool requestConfig(const Config& cfg);
    Config config() const;

    // One iteration of the service task: apply pending config / mode changes,
    // wait for events up to timeoutMs, drain received frames, handle bus-off.
    void service(uint32_t timeoutMs);

    // Bitrate detection probes this rate first (the rate detected before a deep
    // sleep, kept in RTC memory).  Ignored unless it is one of PROBE_RATES.
    void setProbeFirst(uint32_t bitrate);

    // Time (clock) of the last frame received at a known bitrate; 0 = none yet.
    uint32_t lastRxMs() const;

    // Transmit (any task).  Checks the hardware gate, mode and bus state first.
    SendError send(const CANFrameRaw& frame);

    Status status() const;

    // Live capture for buses/can/read.  beginCapture() fails if one is active.
    bool beginCapture(size_t maxFrames);
    std::vector<CANFrame> endCapture();

private:
    void applyConfigLocked(const Config& cfg);
    void startDriverLocked(uint32_t rate, Mode mode);
    void restartLocked();
    void beginProbeLocked();
    void startProbeStepLocked();
    void evaluateProbeLocked(uint32_t now);
    bool rateKnownLocked() const { return detect_ == Detect::Off || detect_ == Detect::Detected; }
    Mode effectiveMode(const Config& cfg, bool gateOn) const {
        return (cfg.listenOnly || !gateOn || !rateKnownLocked()) ? Mode::ListenOnly : Mode::Normal;
    }
    void deliverLocked(const CANFrame& f);
    void drain();
    void handleEvents(uint32_t ev);

    ICanDriver& drv_;
    Clock       clock_;
    Sink        sink_;
    TxGate      gate_;

    mutable std::mutex mu_;
    Config   config_;
    Config   pending_;
    bool     hasPending_   = true;     // first service() starts the driver
    bool     running_      = false;
    bool     startFailed_  = false;
    Mode     mode_         = Mode::ListenOnly;
    bool     gateOn_       = true;
    uint8_t  gateOnCount_  = 0;
    uint32_t busOffCount_  = 0;
    uint32_t recoveries_   = 0;
    uint32_t rxFrames_     = 0;
    uint32_t txFrames_     = 0;
    bool     recoveryScheduled_ = false;
    bool     recovering_   = false;
    uint32_t recoveryAt_   = 0;
    uint32_t backoffMs_    = RECOVERY_BACKOFF_MIN_MS;
    uint32_t lastBusOffAt_ = 0;
    uint32_t lastStartAttempt_ = 0;
    DriverStatus drvStatus_;
    uint32_t activeRate_   = 0;

    Detect   detect_       = Detect::Off;
    size_t   probeIdx_     = 0;
    uint32_t probeStart_   = 0;
    uint32_t probeErr0_    = 0;
    uint32_t probeCount_   = 0;
    uint32_t failedAt_     = 0;
    std::vector<CANFrame> probeBuf_;
    uint32_t probeOrder_[3] = {250000, 500000, 1000000};
    uint32_t lastRxMs_     = 0;

    bool                  capturing_ = false;
    size_t                captureMax_ = 0;
    std::vector<CANFrame> capture_;
};

// Build a BusReadResult from captured frames, with the same dispatch as
// CANBusReader (OBD-II responses / NMEA 2000 PGNs parsed, others raw).
BusReadResult framesToResult(const std::vector<CANFrame>& frames, ParseMode mode,
                             uint32_t durationMs);

// Default sink on the device: every frame to the CAN history, OBD-II
// responses and known NMEA 2000 PGNs also parsed into their histories.
void pushToHistory(BusHistory& history, const CANFrame& frame);

// Parse a hex payload ("0102ff", "01:02:ff", "01 02 ff") of up to 8 bytes.
bool parseHexPayload(const std::string& hex, uint8_t* out, uint8_t& len);

} // namespace can
} // namespace mcp
