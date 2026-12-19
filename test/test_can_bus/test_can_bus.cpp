// test_can_bus.cpp
// CanBus: listen-only default, hardware TX gate, bus-off recovery with
// back-off, frame dispatch / capture, structured send errors.

#include <unity.h>
#include "CanBus.h"
#include "BusHistory.h"
#include <deque>
#include <string>
#include <vector>

using namespace mcp;
using namespace mcp::can;

// ---------------------------------------------------------------------------
// Mock controller driver
// ---------------------------------------------------------------------------
class MockCanDriver : public ICanDriver {
public:
    struct Start { uint32_t bitrate; Mode mode; };
    std::vector<Start>        starts;
    int                       stops = 0;
    int                       recoveriesInitiated = 0;
    int                       restarts = 0;
    bool                      failStart = false;
    bool                      installed = false;
    std::deque<uint32_t>      events;
    std::deque<CANFrameRaw>   rx;
    std::vector<CANFrameRaw>  tx;
    DriverStatus              st;

    bool start(const Config& cfg, Mode mode) override {
        starts.push_back({cfg.bitrate, mode});
        if (failStart) return false;
        installed = true;
        st.state = DriverState::Running;
        return true;
    }
    void stop() override {
        if (installed) ++stops;
        installed = false;
        st.state = DriverState::Stopped;
    }
    uint32_t waitEvents(uint32_t) override {
        if (events.empty()) return rx.empty() ? 0 : EV_RX;
        uint32_t e = events.front();
        events.pop_front();
        return e;
    }
    bool initiateRecovery() override {
        ++recoveriesInitiated;
        st.state = DriverState::Recovering;
        return true;
    }
    bool restartAfterRecovery() override {
        ++restarts;
        st.state = DriverState::Running;
        return true;
    }
    DriverStatus driverStatus() override { return st; }
    bool receive(CANFrameRaw& f, uint32_t) override {
        if (rx.empty()) return false;
        f = rx.front();
        rx.pop_front();
        return true;
    }
    bool send(const CANFrameRaw& f) override {
        tx.push_back(f);
        return true;
    }
};

static uint32_t nowMs = 0;
static uint32_t clockFn() { return nowMs; }

static CANFrameRaw frame(uint32_t id, bool ext, std::initializer_list<uint8_t> data) {
    CANFrameRaw f{};
    f.id = id;
    f.extended = ext;
    f.dlc = static_cast<uint8_t>(data.size());
    int i = 0;
    for (auto b : data) f.data[i++] = b;
    return f;
}

void setUp() { nowMs = 1000; }
void tearDown() {}

// ---------------------------------------------------------------------------

void test_valid_bitrates() {
    TEST_ASSERT_TRUE(validBitrate(125000));
    TEST_ASSERT_TRUE(validBitrate(250000));
    TEST_ASSERT_TRUE(validBitrate(500000));
    TEST_ASSERT_TRUE(validBitrate(1000000));
    TEST_ASSERT_FALSE(validBitrate(0));
    TEST_ASSERT_FALSE(validBitrate(100000));
    TEST_ASSERT_FALSE(validBitrate(800000));
}

void test_first_service_starts_listen_only() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    Config c; c.bitrate = 500000;            // listenOnly defaults to true
    TEST_ASSERT_TRUE(bus.requestConfig(c));
    bus.service(0);
    TEST_ASSERT_EQUAL(1, (int)d.starts.size());
    TEST_ASSERT_EQUAL_UINT32(500000, d.starts[0].bitrate);
    TEST_ASSERT_TRUE(d.starts[0].mode == Mode::ListenOnly);
    auto s = bus.status();
    TEST_ASSERT_TRUE(s.running);
    TEST_ASSERT_TRUE(s.mode == Mode::ListenOnly);
}

void test_invalid_bitrate_rejected() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    Config c; c.bitrate = 123456;
    TEST_ASSERT_FALSE(bus.requestConfig(c));
}

void test_normal_mode_without_gate() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    Config c; c.listenOnly = false;
    bus.requestConfig(c);
    bus.service(0);
    TEST_ASSERT_TRUE(d.starts.back().mode == Mode::Normal);
    TEST_ASSERT_TRUE(bus.send(frame(0x7DF, false, {2, 1, 0x0C})) == SendError::None);
    TEST_ASSERT_EQUAL(1, (int)d.tx.size());
}

void test_send_in_listen_only_is_refused() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    bus.service(0);
    TEST_ASSERT_TRUE(bus.send(frame(0x100, false, {1})) == SendError::ListenOnly);
    TEST_ASSERT_EQUAL(0, (int)d.tx.size());
}

void test_send_before_start_is_not_running() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    TEST_ASSERT_TRUE(bus.send(frame(0x100, false, {1})) == SendError::NotRunning);
}

void test_send_rejects_bad_frames() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    Config c; c.listenOnly = false;
    bus.requestConfig(c);
    bus.service(0);
    CANFrameRaw f = frame(0x800, false, {1});      // > 11 bits, not extended
    TEST_ASSERT_TRUE(bus.send(f) == SendError::InvalidFrame);
    f = frame(0x100, false, {});
    f.dlc = 9;
    TEST_ASSERT_TRUE(bus.send(f) == SendError::InvalidFrame);
}

void test_tx_gate_off_forces_listen_only_and_refuses_send() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    bool txEn = false;
    bus.setTxGate([&] { return txEn; });
    Config c; c.listenOnly = false;           // normal requested
    bus.requestConfig(c);
    bus.service(0);
    TEST_ASSERT_TRUE(d.starts.back().mode == Mode::ListenOnly);
    TEST_ASSERT_TRUE(bus.send(frame(0x100, false, {1})) == SendError::TxDisabledByHardware);
    auto s = bus.status();
    TEST_ASSERT_TRUE(s.hasTxGate);
    TEST_ASSERT_FALSE(s.txGateOn);
    TEST_ASSERT_TRUE(s.mode == Mode::ListenOnly);
}

void test_tx_gate_on_is_debounced() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    bool txEn = true;
    bus.setTxGate([&] { return txEn; });
    Config c; c.listenOnly = false;
    bus.requestConfig(c);
    bus.service(0);                            // sample 1
    TEST_ASSERT_TRUE(d.starts.back().mode == Mode::ListenOnly);
    bus.service(0);                            // sample 2
    TEST_ASSERT_TRUE(bus.status().mode == Mode::ListenOnly);
    bus.service(0);                            // sample 3: ON
    TEST_ASSERT_TRUE(bus.status().mode == Mode::Normal);
    TEST_ASSERT_TRUE(d.starts.back().mode == Mode::Normal);
    TEST_ASSERT_TRUE(bus.send(frame(0x100, false, {1})) == SendError::None);
}

void test_tx_gate_off_takes_effect_immediately() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    bool txEn = true;
    bus.setTxGate([&] { return txEn; });
    Config c; c.listenOnly = false;
    bus.requestConfig(c);
    for (int i = 0; i < 3; ++i) bus.service(0);
    TEST_ASSERT_TRUE(bus.status().mode == Mode::Normal);
    txEn = false;
    // Even before the service task notices, send re-reads the switch.
    TEST_ASSERT_TRUE(bus.send(frame(0x100, false, {1})) == SendError::TxDisabledByHardware);
    bus.service(0);
    TEST_ASSERT_TRUE(bus.status().mode == Mode::ListenOnly);
    TEST_ASSERT_TRUE(d.starts.back().mode == Mode::ListenOnly);
}

void test_gate_bounce_restarts_debounce() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    bool txEn = true;
    bus.setTxGate([&] { return txEn; });
    Config c; c.listenOnly = false;
    bus.requestConfig(c);
    bus.service(0);
    bus.service(0);
    txEn = false;
    bus.service(0);
    txEn = true;
    bus.service(0);
    bus.service(0);
    TEST_ASSERT_TRUE(bus.status().mode == Mode::ListenOnly);
    bus.service(0);
    TEST_ASSERT_TRUE(bus.status().mode == Mode::Normal);
}

void test_frames_go_to_sink_and_capture() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    std::vector<CANFrame> seen;
    bus.setSink([&](const CANFrame& f) { seen.push_back(f); });
    bus.service(0);
    TEST_ASSERT_TRUE(bus.beginCapture(2));
    TEST_ASSERT_FALSE(bus.beginCapture(2));     // one capture at a time
    d.rx.push_back(frame(0x7E8, false, {4, 0x41, 0x0C, 0x0F, 0xA0}));
    d.rx.push_back(frame(0x123, false, {1, 2}));
    d.rx.push_back(frame(0x456, false, {3}));
    bus.service(0);
    TEST_ASSERT_EQUAL(3, (int)seen.size());
    auto cap = bus.endCapture();
    TEST_ASSERT_EQUAL(2, (int)cap.size());     // capped
    TEST_ASSERT_EQUAL_UINT32(0x7E8, cap[0].id);
    TEST_ASSERT_EQUAL_UINT32(3, bus.status().rxFrames);
    TEST_ASSERT_TRUE(bus.beginCapture(0));      // free again
    bus.endCapture();
}

void test_bus_off_recovery_with_backoff() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    Config c; c.listenOnly = false;
    bus.requestConfig(c);
    bus.service(0);

    d.st.state = DriverState::BusOff;
    d.events.push_back(EV_BUS_OFF);
    bus.service(0);
    auto s = bus.status();
    TEST_ASSERT_EQUAL_UINT32(1, s.busOffCount);
    TEST_ASSERT_TRUE(s.busOff());
    TEST_ASSERT_TRUE(s.nextRecoveryMs > 0 && s.nextRecoveryMs <= 100);
    TEST_ASSERT_TRUE(bus.send(frame(0x100, false, {1})) == SendError::BusOff);
    TEST_ASSERT_EQUAL(0, d.recoveriesInitiated);

    nowMs += 50;
    bus.service(0);
    TEST_ASSERT_EQUAL(0, d.recoveriesInitiated);   // back-off not elapsed
    nowMs += 60;
    bus.service(0);
    TEST_ASSERT_EQUAL(1, d.recoveriesInitiated);

    d.events.push_back(EV_RECOVERED);
    bus.service(0);
    TEST_ASSERT_EQUAL(1, d.restarts);
    s = bus.status();
    TEST_ASSERT_EQUAL_UINT32(1, s.recoveries);
    TEST_ASSERT_FALSE(s.busOff());
    TEST_ASSERT_TRUE(bus.send(frame(0x100, false, {1})) == SendError::None);

    // A second bus-off soon after doubles the back-off.
    nowMs += 1000;
    d.st.state = DriverState::BusOff;
    d.events.push_back(EV_BUS_OFF);
    bus.service(0);
    s = bus.status();
    TEST_ASSERT_TRUE(s.nextRecoveryMs > 100 && s.nextRecoveryMs <= 200);
}

void test_bus_off_backoff_resets_after_stable_period() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    bus.service(0);
    d.events.push_back(EV_BUS_OFF);
    bus.service(0);
    nowMs += 200; bus.service(0);
    d.events.push_back(EV_RECOVERED); bus.service(0);
    nowMs += CanBus::RECOVERY_STABLE_MS + 1;
    d.events.push_back(EV_BUS_OFF);
    bus.service(0);
    TEST_ASSERT_TRUE(bus.status().nextRecoveryMs <= CanBus::RECOVERY_BACKOFF_MIN_MS);
}

void test_missed_bus_off_alert_detected_from_status() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    bus.service(0);
    d.st.state = DriverState::BusOff;          // no EV_BUS_OFF event
    bus.service(0);
    TEST_ASSERT_EQUAL_UINT32(1, bus.status().busOffCount);
}

void test_start_failure_is_retried() {
    MockCanDriver d;
    d.failStart = true;
    CanBus bus(d, clockFn);
    bus.service(0);
    TEST_ASSERT_FALSE(bus.status().running);
    TEST_ASSERT_TRUE(bus.status().startFailed);
    nowMs += 1000;
    bus.service(0);
    TEST_ASSERT_EQUAL(1, (int)d.starts.size());   // not yet
    d.failStart = false;
    nowMs += 5000;
    bus.service(0);
    TEST_ASSERT_EQUAL(2, (int)d.starts.size());
    TEST_ASSERT_TRUE(bus.status().running);
}

void test_reconfigure_restarts_driver() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    bus.service(0);
    Config c; c.bitrate = 125000;
    bus.requestConfig(c);
    TEST_ASSERT_EQUAL_UINT32(125000, bus.config().bitrate);   // pending is visible
    bus.service(0);
    TEST_ASSERT_EQUAL(1, d.stops);
    TEST_ASSERT_EQUAL_UINT32(125000, d.starts.back().bitrate);
}

void test_send_error_json_tx_disabled() {
    JsonDocument doc;
    deserializeJson(doc, sendErrorJson(7, SendError::TxDisabledByHardware));
    TEST_ASSERT_EQUAL(7, doc["id"].as<int>());
    TEST_ASSERT_EQUAL(-32013, doc["error"]["code"].as<int>());
    TEST_ASSERT_EQUAL_STRING("txDisabledByHardware", doc["error"]["data"]["error"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("bus.can.tx", doc["error"]["data"]["feature"].as<const char*>());
    TEST_ASSERT_TRUE(doc["error"]["data"]["resolve"].is<const char*>());
}

void test_send_error_json_bus_off_retry() {
    JsonDocument doc;
    deserializeJson(doc, sendErrorJson(1, SendError::BusOff, 150));
    TEST_ASSERT_EQUAL(-32010, doc["error"]["code"].as<int>());
    TEST_ASSERT_EQUAL(150, doc["error"]["data"]["retryAfterMs"].as<int>());
    deserializeJson(doc, sendErrorJson(1, SendError::ListenOnly));
    TEST_ASSERT_EQUAL_STRING("buses/can/config", doc["error"]["data"]["resolve"].as<const char*>());
}

void test_status_json_live_vs_resource() {
    MockCanDriver d;
    CanBus bus(d, clockFn);
    bus.service(0);
    d.st.txErrors = 100;
    bus.service(0);
    JsonDocument a, b;
    bus.status().toJson(a.to<JsonObject>(), false);
    bus.status().toJson(b.to<JsonObject>(), true);
    TEST_ASSERT_EQUAL_STRING("listen-only", a["mode"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("warning", a["errorState"].as<const char*>());
    TEST_ASSERT_TRUE(a["txErrorCounter"].isNull());   // resource stays quiet
    TEST_ASSERT_TRUE(a["txEnable"].isNull());         // no gate on this bus
    TEST_ASSERT_EQUAL(100, b["txErrorCounter"].as<int>());
    TEST_ASSERT_EQUAL(250000, b["bitrate"].as<int>());
}

void test_frames_to_result_dispatch() {
    std::vector<CANFrame> fs(3);
    fs[0].id = 0x7E8; fs[0].dlc = 8;
    fs[0].data[0] = 4; fs[0].data[1] = 0x41; fs[0].data[2] = 0x0D; fs[0].data[3] = 50;  // speed
    fs[1].id = 0x09F80123; fs[1].extended = true; fs[1].dlc = 8;                        // 129025
    fs[2].id = 0x321; fs[2].dlc = 1;
    auto r = framesToResult(fs, ParseMode::PARSED, 100);
    TEST_ASSERT_EQUAL(3, (int)r.framesReceived);
    TEST_ASSERT_EQUAL(1, (int)r.parsedOBDII.size());
    TEST_ASSERT_EQUAL(1, (int)r.parsedNMEA2000.size());
    TEST_ASSERT_EQUAL(1, (int)r.rawFrames.size());
    auto raw = framesToResult(fs, ParseMode::RAW, 100);
    TEST_ASSERT_EQUAL(3, (int)raw.rawFrames.size());
}

void test_push_to_history() {
    BusHistoryConfig cfg;
    cfg.canFrameCount = 4; cfg.nmeaLineCount = 4; cfg.nmea2000Count = 4; cfg.obdiiCount = 4;
    cfg.ramBudgetBytes = 1;
    BUS_HISTORY.setConfig(cfg);
    CANFrame obd; obd.id = 0x7E8; obd.dlc = 8;
    obd.data[0] = 4; obd.data[1] = 0x41; obd.data[2] = 0x0D; obd.data[3] = 50;
    CANFrame other; other.id = 0x321; other.dlc = 1;
    pushToHistory(BUS_HISTORY, obd);
    pushToHistory(BUS_HISTORY, other);
    TEST_ASSERT_EQUAL(2, (int)BUS_HISTORY.snapshotCAN().size());
    TEST_ASSERT_EQUAL(1, (int)BUS_HISTORY.snapshotOBDII().size());
    TEST_ASSERT_EQUAL(0, (int)BUS_HISTORY.snapshotNMEA2000().size());
}

void test_parse_hex_payload() {
    uint8_t b[8]; uint8_t n = 0;
    TEST_ASSERT_TRUE(parseHexPayload("02010c", b, n));
    TEST_ASSERT_EQUAL(3, n);
    TEST_ASSERT_EQUAL_HEX8(0x0C, b[2]);
    TEST_ASSERT_TRUE(parseHexPayload("de:ad be-ef", b, n));
    TEST_ASSERT_EQUAL(4, n);
    TEST_ASSERT_EQUAL_HEX8(0xEF, b[3]);
    TEST_ASSERT_TRUE(parseHexPayload("", b, n));
    TEST_ASSERT_EQUAL(0, n);
    TEST_ASSERT_FALSE(parseHexPayload("abc", b, n));
    TEST_ASSERT_FALSE(parseHexPayload("zz", b, n));
    TEST_ASSERT_FALSE(parseHexPayload("000102030405060708", b, n));   // 9 bytes
}

// ---------------------------------------------------------------------------
// Bitrate detection (Config::autoBitrate)
// ---------------------------------------------------------------------------
static Config autoCfg(bool listenOnly = true) {
    Config c;
    c.autoBitrate = true;
    c.listenOnly = listenOnly;
    return c;
}

// Advance past the current probe window and run one service() pass.
static void endWindow(CanBus& bus) {
    nowMs += CanBus::PROBE_WINDOW_MS;
    bus.service(0);
}

void test_auto_detects_first_rate_with_traffic() {
    MockCanDriver drv;
    CanBus bus(drv, clockFn);
    std::vector<CANFrame> sunk;
    bus.setSink([&](const CANFrame& f) { sunk.push_back(f); });
    TEST_ASSERT_TRUE(bus.requestConfig(autoCfg()));
    bus.service(0);
    TEST_ASSERT_EQUAL(1, drv.starts.size());
    TEST_ASSERT_EQUAL_UINT32(250000, drv.starts[0].bitrate);
    TEST_ASSERT_TRUE(drv.starts[0].mode == Mode::ListenOnly);
    TEST_ASSERT_TRUE(bus.status().detect == Detect::Probing);
    for (int i = 0; i < 3; ++i) drv.rx.push_back(frame(0x100 + i, false, {1, 2}));
    bus.service(0);
    TEST_ASSERT_EQUAL(0, sunk.size());              // held back until the rate is confirmed
    endWindow(bus);
    const Status s = bus.status();
    TEST_ASSERT_TRUE(s.detect == Detect::Detected);
    TEST_ASSERT_EQUAL_UINT32(250000, s.activeBitrate);
    TEST_ASSERT_EQUAL_UINT32(250000, bus.config().bitrate);
    TEST_ASSERT_EQUAL(3, sunk.size());              // replayed to the sink
    TEST_ASSERT_EQUAL_UINT32(3, s.rxFrames);
    TEST_ASSERT_EQUAL(1, drv.starts.size());        // no restart needed in listen-only
}

void test_auto_moves_on_when_silent() {
    MockCanDriver drv;
    CanBus bus(drv, clockFn);
    bus.requestConfig(autoCfg());
    bus.service(0);
    endWindow(bus);                                 // nothing at 250k
    TEST_ASSERT_EQUAL(2, drv.starts.size());
    TEST_ASSERT_EQUAL_UINT32(500000, drv.starts[1].bitrate);
    TEST_ASSERT_EQUAL_UINT32(500000, bus.status().probeBitrate);
    for (int i = 0; i < 4; ++i) drv.rx.push_back(frame(0x7E8, false, {3, 0x41, 0x0C, 0, 0}));
    endWindow(bus);
    TEST_ASSERT_TRUE(bus.status().detect == Detect::Detected);
    TEST_ASSERT_EQUAL_UINT32(500000, bus.status().activeBitrate);
}

void test_auto_rejects_rate_with_bus_errors() {
    MockCanDriver drv;
    CanBus bus(drv, clockFn);
    bus.requestConfig(autoCfg());
    bus.service(0);
    for (int i = 0; i < 3; ++i) drv.rx.push_back(frame(0x100, false, {1}));
    drv.st.busErrors = 40;                          // a wrong rate: mostly errors
    endWindow(bus);
    TEST_ASSERT_TRUE(bus.status().detect == Detect::Probing);
    TEST_ASSERT_EQUAL_UINT32(500000, drv.starts.back().bitrate);
}

void test_auto_too_few_frames_is_not_enough() {
    MockCanDriver drv;
    CanBus bus(drv, clockFn);
    bus.requestConfig(autoCfg());
    bus.service(0);
    drv.rx.push_back(frame(0x100, false, {1}));
    drv.rx.push_back(frame(0x101, false, {1}));
    endWindow(bus);
    TEST_ASSERT_EQUAL_UINT32(500000, drv.starts.back().bitrate);
}

void test_auto_failure_stays_listen_only_at_highest_and_retries() {
    MockCanDriver drv;
    CanBus bus(drv, clockFn);
    std::vector<CANFrame> sunk;
    bus.setSink([&](const CANFrame& f) { sunk.push_back(f); });
    bus.requestConfig(autoCfg(false));              // normal mode requested, no gate
    bus.service(0);
    endWindow(bus);
    endWindow(bus);
    endWindow(bus);
    Status s = bus.status();
    TEST_ASSERT_TRUE(s.detect == Detect::Failed);
    TEST_ASSERT_TRUE(s.running);
    TEST_ASSERT_EQUAL_UINT32(1000000, s.activeBitrate);
    TEST_ASSERT_TRUE(s.mode == Mode::ListenOnly);   // never ACK at an unconfirmed rate
    TEST_ASSERT_FALSE(s.bitrateKnown());
    TEST_ASSERT_TRUE(bus.send(frame(0x123, false, {1})) == SendError::BitrateUnknown);
    drv.rx.push_back(frame(0x100, false, {1}));
    bus.service(0);
    TEST_ASSERT_EQUAL(0, sunk.size());              // untrusted frames are dropped

    JsonDocument doc;
    s.toJson(doc.to<JsonObject>(), true);
    TEST_ASSERT_EQUAL_STRING("notDetected", doc["bitrateDetect"]["state"]);
    TEST_ASSERT_EQUAL_STRING("buses/can/config", doc["bitrateDetect"]["resolve"]);

    const size_t n = drv.starts.size();
    nowMs += CanBus::PROBE_RETRY_MS;
    bus.service(0);
    TEST_ASSERT_EQUAL(n + 1, drv.starts.size());
    TEST_ASSERT_EQUAL_UINT32(250000, drv.starts.back().bitrate);
    TEST_ASSERT_TRUE(bus.status().detect == Detect::Probing);
}

void test_auto_then_normal_mode_after_detection() {
    MockCanDriver drv;
    CanBus bus(drv, clockFn);
    bus.requestConfig(autoCfg(false));
    bus.service(0);
    TEST_ASSERT_TRUE(drv.starts[0].mode == Mode::ListenOnly);
    TEST_ASSERT_TRUE(bus.send(frame(0x123, false, {1})) == SendError::BitrateUnknown);
    for (int i = 0; i < 3; ++i) drv.rx.push_back(frame(0x100, false, {1}));
    endWindow(bus);
    bus.service(0);                                 // mode change follows detection
    TEST_ASSERT_TRUE(drv.starts.back().mode == Mode::Normal);
    TEST_ASSERT_EQUAL_UINT32(250000, drv.starts.back().bitrate);
    TEST_ASSERT_TRUE(bus.send(frame(0x123, false, {1})) == SendError::None);
}

void test_fixed_rate_cancels_probing() {
    MockCanDriver drv;
    CanBus bus(drv, clockFn);
    bus.requestConfig(autoCfg());
    bus.service(0);
    Config fixed;
    fixed.bitrate = 125000;
    TEST_ASSERT_TRUE(bus.requestConfig(fixed));
    bus.service(0);
    const Status s = bus.status();
    TEST_ASSERT_TRUE(s.detect == Detect::Off);
    TEST_ASSERT_TRUE(s.bitrateKnown());
    TEST_ASSERT_EQUAL_UINT32(125000, s.activeBitrate);
    endWindow(bus);                                 // no further probe steps
    TEST_ASSERT_EQUAL_UINT32(125000, drv.starts.back().bitrate);
    JsonDocument doc;
    s.toJson(doc.to<JsonObject>(), true);
    TEST_ASSERT_TRUE(doc["bitrateDetect"].isNull());
}

void test_auto_status_json_while_probing() {
    MockCanDriver drv;
    CanBus bus(drv, clockFn);
    bus.requestConfig(autoCfg());
    bus.service(0);
    nowMs += 500;
    JsonDocument doc;
    bus.status().toJson(doc.to<JsonObject>(), true);
    TEST_ASSERT_EQUAL_STRING("probing", doc["bitrateDetect"]["state"]);
    TEST_ASSERT_EQUAL_UINT32(250000, doc["bitrateDetect"]["probing"]);
    TEST_ASSERT_EQUAL_UINT32(1500, doc["bitrateDetect"]["windowLeftMs"]);
    TEST_ASSERT_EQUAL(3, doc["bitrateDetect"]["rates"].size());
}


void test_probe_hint_goes_first() {
    MockCanDriver drv;
    CanBus bus(drv, clockFn);
    bus.setProbeFirst(500000);
    bus.requestConfig(autoCfg());
    bus.service(0);
    TEST_ASSERT_EQUAL_UINT32(500000, drv.starts[0].bitrate);
    TEST_ASSERT_EQUAL_UINT32(3u * CanBus::PROBE_WINDOW_MS, bus.status().probeTotalLeftMs);
    endWindow(bus);
    TEST_ASSERT_EQUAL_UINT32(250000, drv.starts.back().bitrate);
    endWindow(bus);
    TEST_ASSERT_EQUAL_UINT32(1000000, drv.starts.back().bitrate);
}

void test_probe_hint_failure_ends_on_highest() {
    MockCanDriver drv;
    CanBus bus(drv, clockFn);
    bus.setProbeFirst(1000000);
    bus.requestConfig(autoCfg());
    bus.service(0);
    endWindow(bus);
    endWindow(bus);
    endWindow(bus);                                 // 1M, 250k, 500k all silent
    TEST_ASSERT_TRUE(bus.status().detect == Detect::Failed);
    TEST_ASSERT_EQUAL_UINT32(1000000, bus.status().activeBitrate);
}

void test_probe_hint_ignores_unknown_rate() {
    MockCanDriver drv;
    CanBus bus(drv, clockFn);
    bus.setProbeFirst(125000);
    bus.requestConfig(autoCfg());
    bus.service(0);
    TEST_ASSERT_EQUAL_UINT32(250000, drv.starts[0].bitrate);
}

void test_last_rx_time() {
    MockCanDriver drv;
    CanBus bus(drv, clockFn);
    Config c;
    bus.requestConfig(c);
    bus.service(0);
    TEST_ASSERT_EQUAL_UINT32(0, bus.lastRxMs());
    nowMs = 4242;
    drv.rx.push_back(frame(0x100, false, {1}));
    bus.service(0);
    TEST_ASSERT_EQUAL_UINT32(4242, bus.lastRxMs());
}


int main() {
    UNITY_BEGIN();
    RUN_TEST(test_valid_bitrates);
    RUN_TEST(test_first_service_starts_listen_only);
    RUN_TEST(test_invalid_bitrate_rejected);
    RUN_TEST(test_normal_mode_without_gate);
    RUN_TEST(test_send_in_listen_only_is_refused);
    RUN_TEST(test_send_before_start_is_not_running);
    RUN_TEST(test_send_rejects_bad_frames);
    RUN_TEST(test_tx_gate_off_forces_listen_only_and_refuses_send);
    RUN_TEST(test_tx_gate_on_is_debounced);
    RUN_TEST(test_tx_gate_off_takes_effect_immediately);
    RUN_TEST(test_gate_bounce_restarts_debounce);
    RUN_TEST(test_frames_go_to_sink_and_capture);
    RUN_TEST(test_bus_off_recovery_with_backoff);
    RUN_TEST(test_bus_off_backoff_resets_after_stable_period);
    RUN_TEST(test_missed_bus_off_alert_detected_from_status);
    RUN_TEST(test_start_failure_is_retried);
    RUN_TEST(test_reconfigure_restarts_driver);
    RUN_TEST(test_send_error_json_tx_disabled);
    RUN_TEST(test_send_error_json_bus_off_retry);
    RUN_TEST(test_status_json_live_vs_resource);
    RUN_TEST(test_frames_to_result_dispatch);
    RUN_TEST(test_push_to_history);
    RUN_TEST(test_parse_hex_payload);
    RUN_TEST(test_auto_detects_first_rate_with_traffic);
    RUN_TEST(test_auto_moves_on_when_silent);
    RUN_TEST(test_auto_rejects_rate_with_bus_errors);
    RUN_TEST(test_auto_too_few_frames_is_not_enough);
    RUN_TEST(test_auto_failure_stays_listen_only_at_highest_and_retries);
    RUN_TEST(test_auto_then_normal_mode_after_detection);
    RUN_TEST(test_fixed_rate_cancels_probing);
    RUN_TEST(test_auto_status_json_while_probing);
    RUN_TEST(test_probe_hint_goes_first);
    RUN_TEST(test_probe_hint_failure_ends_on_highest);
    RUN_TEST(test_probe_hint_ignores_unknown_rate);
    RUN_TEST(test_last_rx_time);
    return UNITY_END();
}
