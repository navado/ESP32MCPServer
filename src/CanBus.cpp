#include "CanBus.h"
#include "BusHistory.h"
#include "FeatureModel.h"   // error codes
#include <cctype>
#include <cstring>

namespace mcp {
namespace can {

const char* modeName(Mode m) {
    return m == Mode::Normal ? "normal" : "listen-only";
}

const char* driverStateName(DriverState s) {
    switch (s) {
        case DriverState::Running:    return "running";
        case DriverState::BusOff:     return "bus-off";
        case DriverState::Recovering: return "recovering";
        default:                      return "stopped";
    }
}

const char* detectName(Detect d) {
    switch (d) {
        case Detect::Probing:  return "probing";
        case Detect::Detected: return "detected";
        case Detect::Failed:   return "notDetected";
        default:               return "off";
    }
}

constexpr uint32_t CanBus::PROBE_RATES[];

bool validBitrate(uint32_t b) {
    return b == 125000 || b == 250000 || b == 500000 || b == 1000000;
}

const char* sendErrorName(SendError e) {
    switch (e) {
        case SendError::None:                 return "none";
        case SendError::NotRunning:           return "notRunning";
        case SendError::TxDisabledByHardware: return "txDisabledByHardware";
        case SendError::ListenOnly:           return "listenOnly";
        case SendError::BusOff:               return "busOff";
        case SendError::TxFailed:             return "txFailed";
        case SendError::InvalidFrame:         return "invalidFrame";
        case SendError::BitrateUnknown:       return "bitrateUnknown";
    }
    return "unknown";
}

std::string sendErrorJson(uint32_t id, SendError e, uint32_t retryAfterMs) {
    JsonDocument doc;
    doc["jsonrpc"] = "2.0";
    doc["id"] = id;
    JsonObject err = doc["error"].to<JsonObject>();
    JsonObject data = err["data"].to<JsonObject>();
    data["feature"] = "bus.can.tx";
    data["error"]   = sendErrorName(e);
    switch (e) {
        case SendError::TxDisabledByHardware:
            err["code"] = features::ERR_FEATURE_NOT_READY;
            err["message"] = "CAN transmit disabled by hardware";
            data["reason"]  = "the TX-EN switch (SW3 positions 1+2) is OFF; the controller is "
                              "held in listen-only mode";
            data["resolve"] = "set SW3 positions 1 and 2 ON (physical access)";
            break;
        case SendError::ListenOnly:
            err["code"] = features::ERR_FEATURE_NOT_READY;
            err["message"] = "CAN controller is in listen-only mode";
            data["reason"]  = "listen-only is the default; transmitting needs normal mode";
            data["resolve"] = "buses/can/config";
            break;
        case SendError::NotRunning:
            err["code"] = features::ERR_FEATURE_NOT_READY;
            err["message"] = "CAN controller is not running";
            data["resolve"] = "buses/can/config";
            break;
        case SendError::BusOff:
            err["code"] = features::ERR_FEATURE_BUSY;
            err["message"] = "CAN controller is bus-off";
            data["reason"]  = "too many transmit errors; recovery is in progress";
            if (retryAfterMs) data["retryAfterMs"] = retryAfterMs;
            break;
        case SendError::TxFailed:
            err["code"] = features::ERR_RESOURCE_LIMIT;
            err["message"] = "CAN transmit queue full";
            break;
        case SendError::BitrateUnknown:
            err["code"] = features::ERR_FEATURE_NOT_READY;
            err["message"] = "CAN bitrate not detected";
            data["reason"]  = "the bitrate is set to auto and no rate has been detected yet";
            data["resolve"] = "buses/can/config";
            break;
        case SendError::InvalidFrame:
        default:
            err["code"] = -32602;
            err["message"] = "Invalid CAN frame";
            break;
    }
    std::string out;
    serializeJson(doc, out);
    return out;
}

const char* Status::errorState() const {
    if (!running) return "stopped";
    if (busOff()) return "bus-off";
    const uint32_t m = driver.txErrors > driver.rxErrors ? driver.txErrors : driver.rxErrors;
    if (m >= 128) return "error-passive";
    if (m >= 96)  return "warning";
    return "error-active";
}

void Status::toJson(JsonObject o, bool live) const {
    o["running"]       = running;
    if (startFailed) o["startFailed"] = true;
    o["bitrate"]       = config.autoBitrate ? activeBitrate : config.bitrate;
    if (config.autoBitrate) {
        JsonObject d = o["bitrateDetect"].to<JsonObject>();
        d["state"] = detectName(detect);
        JsonArray rates = d["rates"].to<JsonArray>();
        for (size_t i = 0; i < CanBus::PROBE_RATE_COUNT; ++i) rates.add(CanBus::PROBE_RATES[i]);
        if (detect == Detect::Probing) {
            d["probing"] = probeBitrate;
            if (live) d["windowLeftMs"] = probeLeftMs;
        } else if (detect == Detect::Failed) {
            d["message"] = "no valid traffic at any probed rate: the bus may be idle, or use "
                           "another rate; set one with buses/can/config";
            d["resolve"] = "buses/can/config";
            if (live && nextProbeMs) d["nextProbeMs"] = nextProbeMs;
        }
    }
    o["mode"]          = modeName(mode);
    o["requestedMode"] = config.listenOnly ? "listen-only" : "normal";
    if (hasTxGate) o["txEnable"] = txGateOn;
    o["state"]         = driverStateName(driver.state);
    o["errorState"]    = errorState();
    o["busOff"]        = busOff();
    o["busOffCount"]   = busOffCount;
    o["recoveries"]    = recoveries;
    if (live) {
        o["txErrorCounter"] = driver.txErrors;
        o["rxErrorCounter"] = driver.rxErrors;
        o["rxFrames"]   = rxFrames;
        o["txFrames"]   = txFrames;
        o["rxMissed"]   = driver.rxMissed;
        o["rxOverrun"]  = driver.rxOverrun;
        o["txFailed"]   = driver.txFailed;
        o["busErrors"]  = driver.busErrors;
        o["arbLost"]    = driver.arbLost;
        if (nextRecoveryMs) o["nextRecoveryMs"] = nextRecoveryMs;
    }
}

// ---------------------------------------------------------------------------

CanBus::CanBus(ICanDriver& drv, Clock clock) : drv_(drv), clock_(std::move(clock)) {}

void CanBus::setTxGate(TxGate g) {
    std::lock_guard<std::mutex> lk(mu_);
    gate_ = std::move(g);
    gateOn_ = !gate_;          // with a gate, TX stays off until debounced ON
    gateOnCount_ = 0;
}

bool CanBus::requestConfig(const Config& cfg) {
    if (!cfg.autoBitrate && !validBitrate(cfg.bitrate)) return false;
    std::lock_guard<std::mutex> lk(mu_);
    pending_ = cfg;
    hasPending_ = true;
    return true;
}

Config CanBus::config() const {
    std::lock_guard<std::mutex> lk(mu_);
    return hasPending_ ? pending_ : config_;
}

void CanBus::startDriverLocked(uint32_t rate, Mode mode) {
    drv_.stop();
    mode_ = mode;
    activeRate_ = rate;
    recoveryScheduled_ = false;
    recovering_ = false;
    lastStartAttempt_ = clock_();
    Config c = config_;
    c.bitrate = rate;
    running_ = drv_.start(c, mode);
    startFailed_ = !running_;
    drvStatus_ = running_ ? drv_.driverStatus() : DriverStatus{};
}

void CanBus::applyConfigLocked(const Config& cfg) {
    config_ = cfg;
    if (cfg.autoBitrate) {
        beginProbeLocked();
    } else {
        detect_ = Detect::Off;
        probeBuf_.clear();
        startDriverLocked(cfg.bitrate, effectiveMode(config_, gateOn_));
    }
}

// Restart at the current rate (mode change, start-failure retry).  A failed probe step is
// retried from the same rate.
void CanBus::restartLocked() {
    if (detect_ == Detect::Probing) startProbeStepLocked();
    else startDriverLocked(activeRate_ ? activeRate_ : config_.bitrate, effectiveMode(config_, gateOn_));
}

void CanBus::beginProbeLocked() {
    detect_ = Detect::Probing;
    probeIdx_ = 0;
    startProbeStepLocked();
}

void CanBus::setProbeFirst(uint32_t bitrate) {
    std::lock_guard<std::mutex> lk(mu_);
    size_t at = PROBE_RATE_COUNT;
    for (size_t i = 0; i < PROBE_RATE_COUNT; ++i) if (PROBE_RATES[i] == bitrate) at = i;
    if (at == PROBE_RATE_COUNT) return;
    size_t n = 0;
    probeOrder_[n++] = bitrate;
    for (size_t i = 0; i < PROBE_RATE_COUNT; ++i) if (i != at) probeOrder_[n++] = PROBE_RATES[i];
}

uint32_t CanBus::lastRxMs() const {
    std::lock_guard<std::mutex> lk(mu_);
    return lastRxMs_;
}

void CanBus::startProbeStepLocked() {
    probeBuf_.clear();
    probeCount_ = 0;
    probeStart_ = clock_();
    startDriverLocked(probeOrder_[probeIdx_], Mode::ListenOnly);
    probeErr0_ = drvStatus_.busErrors;
}

void CanBus::evaluateProbeLocked(uint32_t now) {
    if (detect_ != Detect::Probing || !running_ || now - probeStart_ < PROBE_WINDOW_MS) return;
    const uint32_t errors = drvStatus_.busErrors - probeErr0_;
    if (probeCount_ >= PROBE_MIN_FRAMES && errors < probeCount_) {
        detect_ = Detect::Detected;
        config_.bitrate = activeRate_;
        std::vector<CANFrame> frames;
        frames.swap(probeBuf_);
        for (const auto& f : frames) deliverLocked(f);
        rxFrames_ += probeCount_ - static_cast<uint32_t>(frames.size());   // counted, not kept
        // Normal mode, if requested, follows on the next service() (mode-change path).
        return;
    }
    if (++probeIdx_ < PROBE_RATE_COUNT) {
        startProbeStepLocked();
        return;
    }
    // Nothing qualified: stay listen-only at the highest rate and ask for a configured rate.
    detect_ = Detect::Failed;
    failedAt_ = now;
    probeBuf_.clear();
    const uint32_t highest = PROBE_RATES[PROBE_RATE_COUNT - 1];
    if (activeRate_ != highest) startDriverLocked(highest, Mode::ListenOnly);
}

void CanBus::deliverLocked(const CANFrame& f) {
    ++rxFrames_;
    lastRxMs_ = clock_() ? clock_() : 1u;
    if (sink_) sink_(f);
    if (capturing_ && capture_.size() < captureMax_) capture_.push_back(f);
}

void CanBus::service(uint32_t timeoutMs) {
    bool run;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const uint32_t now = clock_();
        if (gate_) {
            if (!gate_()) {
                gateOn_ = false;
                gateOnCount_ = 0;
            } else if (!gateOn_ && ++gateOnCount_ >= TX_GATE_ON_SAMPLES) {
                gateOn_ = true;
            }
        }
        if (hasPending_) {
            hasPending_ = false;
            applyConfigLocked(pending_);
        } else if (!running_ && startFailed_ && now - lastStartAttempt_ >= 5000) {
            restartLocked();
        } else if (detect_ == Detect::Failed && now - failedAt_ >= PROBE_RETRY_MS) {
            beginProbeLocked();
        } else if (running_ && detect_ != Detect::Probing &&
                   effectiveMode(config_, gateOn_) != mode_) {
            startDriverLocked(activeRate_, effectiveMode(config_, gateOn_));
        }
        if (running_ && recoveryScheduled_ && static_cast<int32_t>(now - recoveryAt_) >= 0) {
            recoveryScheduled_ = false;
            recovering_ = drv_.initiateRecovery();
            if (!recovering_) {        // driver refused: retry after the back-off
                recoveryScheduled_ = true;
                recoveryAt_ = now + backoffMs_;
            }
        }
        run = running_;
    }

    // The driver blocks up to timeoutMs even when stopped (no busy loop).
    const uint32_t ev = drv_.waitEvents(timeoutMs);
    if (!run) return;

    std::lock_guard<std::mutex> lk(mu_);
    if (!running_) return;
    handleEvents(ev);
    drain();
    drvStatus_ = drv_.driverStatus();
    evaluateProbeLocked(clock_());
    // A bus-off whose alert was missed (or raised before the alert mask was set)
    if (drvStatus_.state == DriverState::BusOff && !recoveryScheduled_ && !recovering_) {
        handleEvents(EV_BUS_OFF);
    }
}

void CanBus::handleEvents(uint32_t ev) {
    const uint32_t now = clock_();
    if (ev & EV_BUS_OFF) {
        ++busOffCount_;
        if (busOffCount_ > 1 && now - lastBusOffAt_ < RECOVERY_STABLE_MS) {
            backoffMs_ = backoffMs_ * 2 > RECOVERY_BACKOFF_MAX_MS ? RECOVERY_BACKOFF_MAX_MS
                                                                 : backoffMs_ * 2;
        } else {
            backoffMs_ = RECOVERY_BACKOFF_MIN_MS;
        }
        lastBusOffAt_ = now;
        recovering_ = false;
        recoveryScheduled_ = true;
        recoveryAt_ = now + backoffMs_;
    }
    if (ev & EV_RECOVERED) {
        recovering_ = false;
        recoveryScheduled_ = false;
        if (drv_.restartAfterRecovery()) ++recoveries_;
    }
}

void CanBus::drain() {
    CANFrameRaw raw;
    // Bounded so a flooded bus cannot starve the rest of the loop.
    for (int i = 0; i < 256 && drv_.receive(raw, 0); ++i) {
        CANFrame f;
        f.id       = raw.id;
        f.extended = raw.extended;
        f.rtr      = raw.rtr;
        f.dlc      = raw.dlc > 8 ? 8 : raw.dlc;
        std::memcpy(f.data, raw.data, 8);
        if (detect_ == Detect::Probing) {
            // Held back until the rate is confirmed: at a wrong rate these are noise.
            ++probeCount_;
            if (probeBuf_.size() < PROBE_KEEP_FRAMES) probeBuf_.push_back(f);
        } else if (rateKnownLocked()) {
            deliverLocked(f);
        }
    }
}

SendError CanBus::send(const CANFrameRaw& frame) {
    std::lock_guard<std::mutex> lk(mu_);
    if (frame.dlc > 8) return SendError::InvalidFrame;
    if (frame.extended ? frame.id > 0x1FFFFFFFu : frame.id > 0x7FFu) return SendError::InvalidFrame;
    // A fresh read as well as the debounced state: OFF wins immediately.
    if (gate_ && (!gateOn_ || !gate_())) return SendError::TxDisabledByHardware;
    if (!running_) return SendError::NotRunning;
    if (!rateKnownLocked()) return SendError::BitrateUnknown;
    if (config_.listenOnly || mode_ != Mode::Normal) return SendError::ListenOnly;
    if (recoveryScheduled_ || recovering_ || drvStatus_.state == DriverState::BusOff ||
        drvStatus_.state == DriverState::Recovering) {
        return SendError::BusOff;
    }
    if (!drv_.send(frame)) return SendError::TxFailed;
    ++txFrames_;
    return SendError::None;
}

Status CanBus::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    Status s;
    s.running     = running_;
    s.startFailed = startFailed_;
    s.config      = hasPending_ ? pending_ : config_;
    s.mode        = mode_;
    s.hasTxGate   = static_cast<bool>(gate_);
    s.txGateOn    = gateOn_;
    s.driver      = drvStatus_;
    if (recovering_) s.driver.state = DriverState::Recovering;
    else if (recoveryScheduled_) s.driver.state = DriverState::BusOff;
    s.busOffCount = busOffCount_;
    s.recoveries  = recoveries_;
    s.rxFrames    = rxFrames_;
    s.txFrames    = txFrames_;
    s.activeBitrate = running_ ? activeRate_ : 0;
    s.detect      = detect_;
    if (hasPending_ && pending_.autoBitrate != config_.autoBitrate) {
        s.detect = pending_.autoBitrate ? Detect::Probing : Detect::Off;
    }
    if (detect_ == Detect::Probing) {
        s.probeBitrate = probeOrder_[probeIdx_];
        const uint32_t el = clock_() - probeStart_;
        s.probeLeftMs = el < PROBE_WINDOW_MS ? PROBE_WINDOW_MS - el : 0;
        s.probeTotalLeftMs = s.probeLeftMs +
            static_cast<uint32_t>(PROBE_RATE_COUNT - 1 - probeIdx_) * PROBE_WINDOW_MS;
    } else if (detect_ == Detect::Failed) {
        const uint32_t el = clock_() - failedAt_;
        s.nextProbeMs = el < PROBE_RETRY_MS ? PROBE_RETRY_MS - el : 1;
    }
    if (recoveryScheduled_) {
        const int32_t left = static_cast<int32_t>(recoveryAt_ - clock_());
        s.nextRecoveryMs = left > 0 ? static_cast<uint32_t>(left) : 1u;
    }
    return s;
}

bool CanBus::beginCapture(size_t maxFrames) {
    std::lock_guard<std::mutex> lk(mu_);
    if (capturing_) return false;
    capturing_ = true;
    captureMax_ = maxFrames == 0 || maxFrames > CAPTURE_MAX ? CAPTURE_MAX : maxFrames;
    capture_.clear();
    capture_.reserve(captureMax_ < 64 ? captureMax_ : 64);
    return true;
}

std::vector<CANFrame> CanBus::endCapture() {
    std::lock_guard<std::mutex> lk(mu_);
    capturing_ = false;
    std::vector<CANFrame> out;
    out.swap(capture_);
    return out;
}

// ---------------------------------------------------------------------------

BusReadResult framesToResult(const std::vector<CANFrame>& frames, ParseMode mode,
                             uint32_t durationMs) {
    BusReadResult r;
    r.durationMs = durationMs;
    r.framesReceived = frames.size();
    for (const auto& f : frames) {
        if (mode == ParseMode::RAW) {
            r.rawFrames.push_back(f);
        } else if (CANParser::isOBDIIResponse(f)) {
            r.parsedOBDII.push_back(CANParser::parseOBDII(f));
        } else if (CANParser::isNMEA2000(f)) {
            r.parsedNMEA2000.push_back(CANParser::parseNMEA2000(f));
        } else {
            r.rawFrames.push_back(f);
        }
    }
    return r;
}

void pushToHistory(BusHistory& h, const CANFrame& f) {
    h.pushCAN(f);
    if (CANParser::isOBDIIResponse(f)) {
        h.pushOBDII(CANParser::parseOBDII(f));
    } else if (CANParser::isNMEA2000(f)) {
        h.pushNMEA2000(CANParser::parseNMEA2000(f));
    }
}

bool parseHexPayload(const std::string& hex, uint8_t* out, uint8_t& len) {
    std::string digits;
    for (char c : hex) {
        if (c == ':' || c == ' ' || c == '-') continue;
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
        digits += c;
    }
    if (digits.size() % 2 != 0 || digits.size() > 16) return false;
    len = static_cast<uint8_t>(digits.size() / 2);
    for (uint8_t i = 0; i < len; ++i) {
        out[i] = static_cast<uint8_t>(std::stoul(digits.substr(i * 2, 2), nullptr, 16));
    }
    return true;
}

} // namespace can
} // namespace mcp
