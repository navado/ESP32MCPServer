#include "PowerManager.h"

#if defined(ESP32) && !defined(NATIVE_TEST)

#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#if CONFIG_IDF_TARGET_ESP32S3
#include <driver/rtc_io.h>
#endif
#include <esp_sleep.h>
#include <sdkconfig.h>
#include <soc/soc_caps.h>
#if CONFIG_PM_ENABLE
#include <esp_pm.h>
#endif

namespace mcp {

using namespace power;

// Survives deep sleep (not a power cycle): wake-loop guard, CAN bitrate hint.
RTC_DATA_ATTR static Retained g_retained;

static const char* const NVS_NS = "power";

static bool usbHostConnected() {
#if ARDUINO_USB_CDC_ON_BOOT && ARDUINO_USB_MODE
    return HWCDC::isPlugged();     // start-of-frame packets seen: a host, not just a charger
#else
    return false;
#endif
}

static WakeCause readWakeCause(int wakePin, int canRxPin) {
    switch (esp_sleep_get_wakeup_cause()) {
#if SOC_PM_SUPPORT_EXT1_WAKEUP
        case ESP_SLEEP_WAKEUP_EXT1: {
            const uint64_t st = esp_sleep_get_ext1_wakeup_status();
            if (wakePin >= 0 && (st & (1ULL << wakePin))) return WakeCause::Comparator;
            if (canRxPin >= 0 && (st & (1ULL << canRxPin))) return WakeCause::Can;
            return WakeCause::Other;
        }
#endif
        case ESP_SLEEP_WAKEUP_TIMER:     return WakeCause::Timer;
        case ESP_SLEEP_WAKEUP_UNDEFINED: return WakeCause::PowerOn;   // reset or power-on
        default:                         return WakeCause::Other;
    }
}

[[noreturn]] static void sleepNow(const Plan& plan, int wakePin_, int canRxPin_,
                                  const std::function<void()>& beforeSleep) {
    Serial.printf("[power] deep sleep (%s): comparator %s, CAN wake %s, timer %u s\n",
                  reasonName(plan.reason), plan.armComparator ? "on" : "off",
                  plan.armCan ? "on" : "off", static_cast<unsigned>(plan.timerMs / 1000));
    if (beforeSleep) beforeSleep();
    Serial.flush();
    delay(50);
    // Every non-RTC pad goes high-impedance in deep sleep; the board's pulls then
    // hold CAN STB high (standby), VSENSE_EN / QWIIC_EN / UART1_DE low.
    uint64_t mask = 0;
    if (plan.armComparator && wakePin_ >= 0) mask |= 1ULL << wakePin_;
    if (plan.armCan && canRxPin_ >= 0) mask |= 1ULL << canRxPin_;
#if CONFIG_IDF_TARGET_ESP32S3   // ext1 any-low on RTC GPIOs; deep sleep is only planned on ESP32MCPBoard
    if (mask) {
        // Both inputs are driven push-pull (TLV7031 output, TCAN1042V RXD): no pulls.
        for (int pin : {wakePin_, canRxPin_}) {
            if (pin < 0 || !(mask & (1ULL << pin))) continue;
            rtc_gpio_pullup_dis(static_cast<gpio_num_t>(pin));
            rtc_gpio_pulldown_dis(static_cast<gpio_num_t>(pin));
        }
        esp_sleep_enable_ext1_wakeup(mask, ESP_EXT1_WAKEUP_ANY_LOW);
    }
#else
    (void)mask;
#endif
    if (plan.timerMs) esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(plan.timerMs) * 1000ULL);
    esp_deep_sleep_start();
}

// ext1 leaves its pads routed to the RTC IO mux after the wake: hand them back
// to the GPIO matrix, or the TWAI controller never sees CAN RXD.
static void releaseWakePads(int wakePin, int canRxPin) {
#if CONFIG_IDF_TARGET_ESP32S3
    for (int pin : {wakePin, canRxPin}) {
        if (pin >= 0 && rtc_gpio_is_valid_gpio(static_cast<gpio_num_t>(pin))) {
            rtc_gpio_deinit(static_cast<gpio_num_t>(pin));
        }
    }
#else
    (void)wakePin; (void)canRxPin;
#endif
}

static void loadConfigInto(Config& c) {
    Preferences p;
    if (!p.begin(NVS_NS, true)) return;   // nothing stored yet
    c.mode  = static_cast<Mode>(p.getUChar("mode", static_cast<uint8_t>(c.mode)));
    if (c.mode > Mode::Low) c.mode = Mode::Balanced;
    c.sleep = p.getUChar("sleep", static_cast<uint8_t>(c.sleep)) ? SleepPolicy::Auto : SleepPolicy::Never;
    c.chargingVin       = p.getFloat("chg", c.chargingVin);
    c.lowBatteryVin     = p.getFloat("low", c.lowBatteryVin);
    c.idleBeforeSleepMs = p.getUInt("idle", c.idleBeforeSleepMs);
    c.wakeGraceMs       = p.getUInt("grace", c.wakeGraceMs);
    c.canQuietMs        = p.getUInt("canq", c.canQuietMs);
    c.clientQuietMs     = p.getUInt("cliq", c.clientQuietMs);
    c.lowBatteryHoldMs  = p.getUInt("lowhold", c.lowBatteryHoldMs);
    c.pollMs            = p.getUInt("poll", c.pollMs);
    c.maxQuietCanWakes  = p.getUChar("maxq", c.maxQuietCanWakes);
    p.end();
    c.sanitize();
}

void PowerManager::timerWakeRecheck(int wakePin, int canRxPin, float vin, bool wakePinLow) {
    if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_TIMER) return;
    Config cfg;
    cfg.sleep = SleepPolicy::Auto;   // only reached on a board that slept, i.e. deep sleep enabled
    loadConfigInto(cfg);
    // A host plugged in while the board slept enumerates within a few hundred ms.
    bool usb = false;
    for (int i = 0; i < 6 && !usb; ++i) { delay(50); usb = usbHostConnected(); }
    const Plan plan = Policy::timerRecheck(cfg, g_retained, vin, true, wakePinLow, usb);
    if (!plan.sleep) {
        Serial.println("[power] timer wake: conditions changed, starting up");
        return;
    }
    Serial.printf("[power] timer wake: VIN %.2f V, engine off: back to sleep\n", vin);
    sleepNow(plan, wakePin, canRxPin, nullptr);
}

void PowerManager::begin(bool hasComparator, int wakePin, int canRxPin, Hooks hooks) {
    std::lock_guard<std::mutex> lk(mu_);
    hooks_ = std::move(hooks);
    hasComparator_ = hasComparator;
    wakePin_ = wakePin;
    canRxPin_ = canRxPin;
    const WakeCause cause = readWakeCause(wakePin, canRxPin);
    if (cause == WakeCause::PowerOn) g_retained.reset();   // RTC memory is not cleared by every reset
    releaseWakePads(wakePin, canRxPin);
    // Default: deep sleep on boards that can wake from it.
    Config cfg;
    cfg.sleep = hasComparator ? SleepPolicy::Auto : SleepPolicy::Never;
    policy_.setConfig(cfg);
    policy_.begin(hasComparator, cause, g_retained, millis());
#if CONFIG_PM_ENABLE
    esp_pm_lock_handle_t h = nullptr;
    if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "usb-host", &h) == ESP_OK) usbLock_ = h;
    h = nullptr;
    if (esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "serial-bus", &h) == ESP_OK) serialLock_ = h;
#endif
    Config loaded = policy_.config();
    loadConfigInto(loaded);
    policy_.setConfig(loaded);
    applyModeLocked();
    Serial.printf("[power] wake cause %s, mode %s, deep sleep %s\n", wakeCauseName(cause),
                  modeName(policy_.config().mode),
                  policy_.canSleep() ? "auto" : "off");
}

bool PowerManager::pmSupported() const {
#if CONFIG_PM_ENABLE
    return true;
#else
    return false;
#endif
}

void PowerManager::applyModeLocked() {
    const Mode m = policy_.config().mode;
#if CONFIG_PM_ENABLE
    esp_pm_config_t pm = {};
    pm.max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    // 80 MHz floor: WiFi needs an 80 MHz APB while it is active (it holds its own locks).
    pm.min_freq_mhz = m == Mode::Performance ? CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ : 80;
#if CONFIG_FREERTOS_USE_TICKLESS_IDLE
    pm.light_sleep_enable = m == Mode::Low;
#else
    pm.light_sleep_enable = false;
#endif
    const esp_err_t e = esp_pm_configure(&pm);
    pmOk_ = e == ESP_OK;
    if (!pmOk_) Serial.printf("[power] esp_pm_configure failed: %s\n", esp_err_to_name(e));
#endif
    // WiFi + BLE coexistence requires modem sleep: then performance keeps it.
    WiFi.setSleep(m == Mode::Performance ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
}

void PowerManager::updateLocksLocked(bool usbHost, bool serial) {
#if CONFIG_PM_ENABLE
    auto set = [](void* lock, bool want, bool& held) {
        if (!lock || want == held) return;
        auto h = static_cast<esp_pm_lock_handle_t>(lock);
        if (want ? esp_pm_lock_acquire(h) == ESP_OK : esp_pm_lock_release(h) == ESP_OK) held = want;
    };
    set(usbLock_, usbHost, usbHeld_);
    set(serialLock_, serial, serialHeld_);
#else
    (void)usbHost; (void)serial;
#endif
}

Inputs PowerManager::inputs() {
    Inputs in;
    in.now = millis();
    float v = 0.0f;
    in.vinValid = hooks_.vin && hooks_.vin(v);
    in.vin = v;
    in.wakePinLow   = hooks_.wakePinLow ? hooks_.wakePinLow() : false;
    in.lastCanRxMs  = hooks_.lastCanRxMs ? hooks_.lastCanRxMs() : 0;
    in.lastClientMs = hooks_.lastClientMs ? hooks_.lastClientMs() : 0;
    in.usbHost      = usbHostConnected();
    return in;
}

void PowerManager::service() {
    const Inputs in = inputs();
    const bool serial = hooks_.serialRunning && hooks_.serialRunning();
    Plan plan;
    {
        std::lock_guard<std::mutex> lk(mu_);
        lastIn_ = in;
        updateLocksLocked(in.usbHost, serial);
        plan = policy_.tick(in);
        if (plan.sleep) policy_.noteSleeping(plan);
    }
    if (plan.sleep) enterDeepSleep(plan);
}

void PowerManager::enterDeepSleep(const Plan& plan) {
    sleepNow(plan, wakePin_, canRxPin_, hooks_.beforeSleep);
}

uint32_t PowerManager::canBitrateHint() const {
    std::lock_guard<std::mutex> lk(mu_);
    return g_retained.canBitrateHint;
}

void PowerManager::setCanBitrateHint(uint32_t bitrate) {
    std::lock_guard<std::mutex> lk(mu_);
    g_retained.canBitrateHint = bitrate;
}

Config PowerManager::config() const {
    std::lock_guard<std::mutex> lk(mu_);
    return policy_.config();
}

void PowerManager::setConfig(const Config& cfg) {
    std::lock_guard<std::mutex> lk(mu_);
    policy_.setConfig(cfg);
    saveConfigLocked();
    applyModeLocked();
}

void PowerManager::saveConfigLocked() {
    const Config& c = policy_.config();
    Preferences p;
    if (!p.begin(NVS_NS, false)) return;
    p.putUChar("mode", static_cast<uint8_t>(c.mode));
    p.putUChar("sleep", c.sleep == SleepPolicy::Auto ? 1 : 0);
    p.putFloat("chg", c.chargingVin);
    p.putFloat("low", c.lowBatteryVin);
    p.putUInt("idle", c.idleBeforeSleepMs);
    p.putUInt("grace", c.wakeGraceMs);
    p.putUInt("canq", c.canQuietMs);
    p.putUInt("cliq", c.clientQuietMs);
    p.putUInt("lowhold", c.lowBatteryHoldMs);
    p.putUInt("poll", c.pollMs);
    p.putUChar("maxq", c.maxQuietCanWakes);
    p.end();
}

void PowerManager::featuresJson(JsonObject o) {
    std::lock_guard<std::mutex> lk(mu_);
    o["mode"] = modeName(policy_.config().mode);
    o["frequencyScaling"] = pmSupported();
    o["deepSleep"] = policy_.canSleep();
    o["wakeCause"] = wakeCauseName(policy_.wakeCause());
}

void PowerManager::statusJson(JsonObject o) {
    std::lock_guard<std::mutex> lk(mu_);
    policy_.toJson(o, lastIn_);
    o["cpuMHz"] = getCpuFrequencyMhz();
    o["frequencyScaling"] = pmSupported() && pmOk_ && policy_.config().mode != Mode::Performance;
#if CONFIG_FREERTOS_USE_TICKLESS_IDLE
    o["lightSleep"] = pmOk_ && policy_.config().mode == Mode::Low;
#else
    o["lightSleep"] = false;
#endif
    JsonArray locks = o["lightSleepBlockedBy"].to<JsonArray>();
    if (usbHeld_) locks.add("usbHost");
    if (serialHeld_) locks.add("serialBus");
    if (g_retained.canBitrateHint) o["canBitrateHint"] = g_retained.canBitrateHint;
}

} // namespace mcp

#endif
