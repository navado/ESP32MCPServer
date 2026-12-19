#include "PowerPolicy.h"
#include <cstring>

namespace mcp {
namespace power {

const char* modeName(Mode m) {
    switch (m) {
        case Mode::Performance: return "performance";
        case Mode::Low:         return "low";
        default:                return "balanced";
    }
}

bool parseMode(const char* s, Mode& out) {
    if (!s) return false;
    if (!std::strcmp(s, "performance")) { out = Mode::Performance; return true; }
    if (!std::strcmp(s, "balanced"))    { out = Mode::Balanced;    return true; }
    if (!std::strcmp(s, "low"))         { out = Mode::Low;         return true; }
    return false;
}

const char* sleepPolicyName(SleepPolicy p) { return p == SleepPolicy::Auto ? "auto" : "never"; }

const char* wakeCauseName(WakeCause c) {
    switch (c) {
        case WakeCause::Comparator: return "vinComparator";
        case WakeCause::Can:        return "canActivity";
        case WakeCause::Timer:      return "timer";
        case WakeCause::Other:      return "other";
        default:                    return "powerOn";
    }
}

const char* reasonName(Reason r) {
    switch (r) {
        case Reason::EngineOff:  return "engineOff";
        case Reason::LowBattery: return "lowBattery";
        default:                 return "none";
    }
}

template <typename T, typename L, typename H>
static bool clampTo(T& v, L lo, H hi) {   // L/H differ from T on Xtensa (uint32_t is unsigned long)
    if (v < static_cast<T>(lo)) { v = static_cast<T>(lo); return false; }
    if (v > static_cast<T>(hi)) { v = static_cast<T>(hi); return false; }
    return true;
}

bool Config::sanitize() {
    bool ok = true;
    ok &= clampTo(chargingVin, 12.5f, 15.0f);
    ok &= clampTo(lowBatteryVin, 10.5f, 12.6f);
    if (lowBatteryVin >= chargingVin) { lowBatteryVin = chargingVin - 0.5f; ok = false; }
    ok &= clampTo(usbOnlyVin, 3.0f, 6.0f);
    ok &= clampTo(idleBeforeSleepMs, 10000u, 24u * 3600u * 1000u);
    ok &= clampTo(wakeGraceMs, 10000u, idleBeforeSleepMs);
    ok &= clampTo(canQuietMs, 1000u, 3600u * 1000u);
    ok &= clampTo(clientQuietMs, 1000u, 3600u * 1000u);
    ok &= clampTo(lowBatteryHoldMs, 1000u, 3600u * 1000u);
    ok &= clampTo(pollMs, 60u * 1000u, 24u * 3600u * 1000u);
    ok &= clampTo(maxQuietCanWakes, 1, 20);
    return ok;
}

void Policy::begin(bool hasComparator, WakeCause cause, Retained& retained, uint32_t now) {
    hasComparator_ = hasComparator;
    cause_ = cause;
    ret_ = &retained;
    if (!ret_->valid()) ret_->reset();
    bootMs_ = now;
    belowSince_ = lowSince_ = 0;
    sawActivity_ = false;
    last_ = Plan();
    holdReason_ = "starting";
}

uint32_t Policy::idleThresholdMs() const {
    // After a wake that may be spurious (door opened, comparator spread, poll
    // timer), give up sooner than after a real power-on.
    return cause_ == WakeCause::PowerOn ? cfg_.idleBeforeSleepMs : cfg_.wakeGraceMs;
}

Plan Policy::tick(const Inputs& in) {
    Retained& r = ret_ ? *ret_ : ownRet_;
    Plan p;
    const bool clientRecent = in.lastClientMs != 0 && in.now - in.lastClientMs < cfg_.clientQuietMs;
    const bool canRecent    = in.lastCanRxMs != 0 && in.now - in.lastCanRxMs < cfg_.canQuietMs;
    const bool charging     = in.vinValid && in.vin >= cfg_.chargingVin;
    if (charging || clientRecent) {
        sawActivity_ = true;
        r.quietCanWakes = 0;
    }

    auto hold = [&](const char* why) {
        belowSince_ = lowSince_ = 0;
        holdReason_ = why;
        last_ = p;
        return p;
    };
    if (!canSleep())            return hold(hasComparator_ ? "sleep policy is never" : "no wake comparator");
    if (!in.vinValid)           return hold("no VIN sample yet");
    if (in.vin < cfg_.usbOnlyVin) return hold("USB power only");
    if (in.usbHost)             return hold("USB host connected");
    if (charging)               return hold("charging");

    // VIN below the charging threshold: engine off (or idling with a weak alternator).
    const uint32_t now = in.now ? in.now : 1u;   // 0 marks "not started"
    if (!belowSince_) belowSince_ = now;
    if (in.vin < cfg_.lowBatteryVin) {
        if (!lowSince_) lowSince_ = now;
    } else {
        lowSince_ = 0;
    }

    // Wake-loop guard: count this boot as a quiet CAN wake if it was one.
    const uint8_t nextQuiet = sawActivity_ ? 0
                            : (cause_ == WakeCause::Can ? static_cast<uint8_t>(r.quietCanWakes + 1)
                                                        : r.quietCanWakes);

    if (lowSince_ && now - lowSince_ >= cfg_.lowBatteryHoldMs) {
        p.sleep = true;
        p.reason = Reason::LowBattery;
        p.armComparator = !in.wakePinLow;
        p.armCan = false;                       // protect the battery: engine start only
        p.timerMs = cfg_.pollMs;
        holdReason_ = "sleeping: low battery";
        last_ = p;
        return p;
    }
    if (now - belowSince_ < idleThresholdMs()) { holdReason_ = "engine off, waiting"; last_ = p; return p; }
    if (canRecent)                             { holdReason_ = "CAN traffic";         last_ = p; return p; }
    if (clientRecent)                          { holdReason_ = "client active";       last_ = p; return p; }

    p.sleep = true;
    p.reason = Reason::EngineOff;
    p.armComparator = !in.wakePinLow;
    p.armCan = nextQuiet < cfg_.maxQuietCanWakes;
    // Always keep a timer: it covers a comparator stuck low and a disarmed CAN wake.
    p.timerMs = cfg_.pollMs;
    holdReason_ = "sleeping: engine off";
    last_ = p;
    return p;
}

void Policy::noteSleeping(const Plan& p) {
    Retained& r = ret_ ? *ret_ : ownRet_;
    if (sawActivity_) r.quietCanWakes = 0;
    else if (cause_ == WakeCause::Can && r.quietCanWakes < 255) ++r.quietCanWakes;
    r.lastReason = static_cast<uint8_t>(p.reason);
    r.lastArmCan = p.armCan ? 1 : 0;
    ++r.sleeps;
}

Plan Policy::timerRecheck(const Config& cfgIn, Retained& r, float vin, bool vinValid,
                          bool wakePinLow, bool usbHost) {
    Config cfg = cfgIn;
    cfg.sanitize();
    Plan p;
    if (cfg.sleep != SleepPolicy::Auto || !r.valid() || !vinValid) return p;
    if (vin < cfg.usbOnlyVin || vin >= cfg.chargingVin || wakePinLow || usbHost) return p;
    p.sleep = true;
    p.reason = static_cast<Reason>(r.lastReason <= static_cast<uint8_t>(Reason::LowBattery)
                                   ? r.lastReason : 0);
    if (p.reason == Reason::None) p.reason = Reason::EngineOff;
    p.armComparator = true;                                  // pin is high: arming is safe
    p.armCan = r.lastArmCan && p.reason != Reason::LowBattery;
    p.timerMs = cfg.pollMs;
    ++r.sleeps;
    ++r.timerRechecks;
    return p;
}

void Policy::toJson(JsonObject o, const Inputs& in) const {
    const Retained& r = ret_ ? *ret_ : ownRet_;
    o["mode"]  = modeName(cfg_.mode);
    o["sleep"] = sleepPolicyName(cfg_.sleep);
    o["deepSleepCapable"] = hasComparator_;
    o["wakeCause"] = wakeCauseName(cause_);
    if (in.vinValid) {
        o["vin"] = static_cast<float>(static_cast<int>(in.vin * 100.0f + 0.5f)) / 100.0f;
        o["source"] = in.vin < cfg_.usbOnlyVin ? "usb" : "vin";
    }
    o["state"] = holdReason_;
    if (belowSince_ && canSleep()) {
        const uint32_t el = in.now - belowSince_;
        const uint32_t th = idleThresholdMs();
        o["sleepInMs"] = el < th ? th - el : 0;
    }
    o["quietCanWakes"] = r.quietCanWakes;
    o["timerRechecks"] = r.timerRechecks;
    o["sleeps"] = r.sleeps;
    if (r.lastReason) o["lastSleepReason"] = reasonName(static_cast<Reason>(r.lastReason));
    JsonObject c = o["config"].to<JsonObject>();
    c["chargingVin"]       = cfg_.chargingVin;
    c["lowBatteryVin"]     = cfg_.lowBatteryVin;
    c["idleBeforeSleepMs"] = cfg_.idleBeforeSleepMs;
    c["wakeGraceMs"]       = cfg_.wakeGraceMs;
    c["canQuietMs"]        = cfg_.canQuietMs;
    c["clientQuietMs"]     = cfg_.clientQuietMs;
    c["lowBatteryHoldMs"]  = cfg_.lowBatteryHoldMs;
    c["pollMs"]            = cfg_.pollMs;
    c["maxQuietCanWakes"]  = cfg_.maxQuietCanWakes;
}

} // namespace power
} // namespace mcp
