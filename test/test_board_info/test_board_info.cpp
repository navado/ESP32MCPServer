// test_board_info.cpp
// ESP32MCPBoard runtime identification against the GENERATED header
// (boards/board_esp32mcp_board.h): strap classification, capabilities, VIN
// sequencing, switch polarity, warnings, OBD wake policy, I2C bus recovery.

#include <unity.h>
#include "BoardInfo.h"
#include "boards/board_esp32mcp_board.h"
#include <map>
#include <string>
#include <vector>

using namespace mcp::board;

// ---------------------------------------------------------------------------
// Mock HAL: records the order of pin writes, delays and ADC reads.
// ---------------------------------------------------------------------------
class MockHal : public IBoardHal {
public:
    std::map<int, uint32_t> adc;
    std::map<int, bool>     level;     // input levels / last written outputs
    std::vector<std::string> log;
    uint32_t now = 0;

    uint32_t analogMv(int pin) override {
        log.push_back("adc" + std::to_string(pin) + "@" + std::to_string(now));
        return adc[pin];
    }
    bool digitalRead(int pin) override { return level.count(pin) ? level[pin] : true; }
    void digitalWrite(int pin, bool high) override {
        level[pin] = high;
        log.push_back("w" + std::to_string(pin) + (high ? "H" : "L"));
    }
    void delayMs(uint32_t ms) override { now += ms; }
    uint32_t uptimeMs() override { return now; }
};

void setUp() {}
void tearDown() {}

// ---------------------------------------------------------------------------

void test_generated_header_matches_hardware_review() {
    TEST_ASSERT_EQUAL(2, BOARD_PIN_ADC_ID);
    TEST_ASSERT_EQUAL(1, BOARD_PIN_ADC_VIN);
    TEST_ASSERT_EQUAL(6, BOARD_PIN_VSENSE_EN);
    TEST_ASSERT_EQUAL(4, BOARD_CAN_TX);
    TEST_ASSERT_EQUAL(5, BOARD_CAN_RX);
    TEST_ASSERT_EQUAL(21, BOARD_PIN_TXEN_SENSE);
    TEST_ASSERT_EQUAL(7, BOARD_PIN_TERM_SENSE);
    TEST_ASSERT_EQUAL(47, BOARD_PIN_CAN_STB);
    TEST_ASSERT_EQUAL(10, BOARD_PIN_QWIIC_EN);
    TEST_ASSERT_EQUAL(16, BOARD_UART1_RX);
    TEST_ASSERT_EQUAL(17, BOARD_UART1_TX);
    TEST_ASSERT_EQUAL(38, BOARD_PIN_UART1_DE);
    TEST_ASSERT_EQUAL(0, BOARD_UART1_RX_ON_OBD);
    TEST_ASSERT_EQUAL(0, BOARD_UART2_RX_ON_MARINE);
    TEST_ASSERT_TRUE(BOARD_STRAP_SETTLE_MS >= 50);
    TEST_ASSERT_TRUE(BOARD_VIN_SETTLE_MS >= 5);
}

void test_bands_are_ordered_and_disjoint() {
    auto b = strapBands();
    TEST_ASSERT_EQUAL(3, (int)b.size());
    for (size_t i = 0; i < b.size(); ++i) {
        TEST_ASSERT_TRUE(b[i].minMv < b[i].expectedMv);
        TEST_ASSERT_TRUE(b[i].expectedMv < b[i].maxMv);
        if (i) TEST_ASSERT_EQUAL_UINT32(b[i - 1].maxMv, b[i].minMv);
    }
    // Thresholds near the review's ~633 / ~1497 mV, and outside the 1.4-2.0 V
    // power-up zone only for the threshold, not for any nominal value.
    TEST_ASSERT_UINT32_WITHIN(20, 633, b[1].minMv);
    TEST_ASSERT_UINT32_WITHIN(40, 1497, b[2].minMv);
}

void test_classify_nominal_values() {
    TEST_ASSERT_TRUE(classifyStrap(BOARD_STRAP_LAB_MV) == Variant::Lab);
    TEST_ASSERT_TRUE(classifyStrap(BOARD_STRAP_MARINE_MV) == Variant::Marine);
    TEST_ASSERT_TRUE(classifyStrap(BOARD_STRAP_OBD_MV) == Variant::Obd);
}

void test_classify_monte_carlo_extremes() {
    // Hardware review Monte Carlo band edges.
    TEST_ASSERT_TRUE(classifyStrap(454) == Variant::Lab);
    TEST_ASSERT_TRUE(classifyStrap(552) == Variant::Lab);
    TEST_ASSERT_TRUE(classifyStrap(713) == Variant::Marine);
    TEST_ASSERT_TRUE(classifyStrap(831) == Variant::Marine);
    TEST_ASSERT_TRUE(classifyStrap(2163) == Variant::Obd);
    TEST_ASSERT_TRUE(classifyStrap(2400) == Variant::Obd);
}

void test_classify_unknown() {
    TEST_ASSERT_TRUE(classifyStrap(0) == Variant::Unknown);      // strap missing / shorted
    TEST_ASSERT_TRUE(classifyStrap(200) == Variant::Unknown);
    TEST_ASSERT_TRUE(classifyStrap(3100) == Variant::Unknown);   // pulled to 3V3 / open bottom
}

void test_capabilities_per_variant() {
    auto lab = capabilitiesFor(Variant::Lab);
    TEST_ASSERT_TRUE(lab.can && lab.rs485 && lab.ttl && lab.uart1 && lab.uart2);
    TEST_ASSERT_FALSE(lab.opto0183 || lab.talker0183 || lab.wake);

    auto marine = capabilitiesFor(Variant::Marine);
    TEST_ASSERT_TRUE(marine.can && marine.opto0183 && marine.talker0183 && marine.uart1);
    TEST_ASSERT_FALSE(marine.uart2 || marine.rs485 || marine.ttl);
    TEST_ASSERT_EQUAL_UINT32(250000, marine.defaultCanBitrate);
    TEST_ASSERT_TRUE(marine.termination == TermExpect::Off);

    auto obd = capabilitiesFor(Variant::Obd);
    TEST_ASSERT_TRUE(obd.can && obd.wake && obd.uart2);
    TEST_ASSERT_FALSE(obd.uart1);
    TEST_ASSERT_FALSE(obd.kline);                 // K-line is DNP
    TEST_ASSERT_EQUAL_UINT32(500000, obd.defaultCanBitrate);
}

void test_unknown_gets_safe_defaults() {
    auto u = capabilitiesFor(Variant::Unknown);
    TEST_ASSERT_TRUE(u.can);
    TEST_ASSERT_TRUE(u.uart1);
    TEST_ASSERT_FALSE(u.rs485 || u.talker0183 || u.ttl || u.kline || u.wake || u.uart2);
}

void test_detect_waits_for_strap_settle() {
    MockHal h;
    h.adc[BOARD_PIN_ADC_ID] = 770;
    Board b(h);
    b.detect();
    TEST_ASSERT_TRUE(b.variant() == Variant::Marine);
    TEST_ASSERT_EQUAL_UINT32(770, b.strapMv());
    TEST_ASSERT_EQUAL(1, (int)h.log.size());
    TEST_ASSERT_EQUAL_STRING(("adc2@" + std::to_string(BOARD_STRAP_SETTLE_MS)).c_str(),
                             h.log[0].c_str());
    TEST_ASSERT_TRUE(b.capabilities().opto0183);
}

void test_detect_late_boot_does_not_wait() {
    MockHal h;
    h.now = 5000;
    h.adc[BOARD_PIN_ADC_ID] = 2270;
    Board b(h);
    b.detect();
    TEST_ASSERT_EQUAL_UINT32(5000, h.now);
    TEST_ASSERT_TRUE(b.variant() == Variant::Obd);
}

void test_vin_sequence_and_ratio() {
    MockHal h;
    h.now = 1000;
    h.adc[BOARD_PIN_ADC_VIN] = 800;        // 800 mV * 16 = 12.8 V
    Board b(h);
    float v = b.sampleVin();
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.8f * BOARD_VIN_DIV_RATIO, v);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 12.8f, v);
    TEST_ASSERT_EQUAL(3, (int)h.log.size());
    TEST_ASSERT_EQUAL_STRING("w6H", h.log[0].c_str());
    TEST_ASSERT_EQUAL_STRING(("adc1@" + std::to_string(1000 + BOARD_VIN_SETTLE_MS)).c_str(),
                             h.log[1].c_str());
    TEST_ASSERT_EQUAL_STRING("w6L", h.log[2].c_str());
    TEST_ASSERT_FLOAT_WITHIN(0.001f, v, b.lastVin());
}

void test_switches_read_low_as_on() {
    MockHal h;
    Board b(h);
    h.level[BOARD_PIN_TXEN_SENSE] = true;    // pulled up: open
    h.level[BOARD_PIN_TERM_SENSE] = false;   // grounded by SW3: ON
    TEST_ASSERT_FALSE(b.txEnableSwitchOn());
    TEST_ASSERT_TRUE(b.terminationOn());
}

void test_qwiic_power() {
    MockHal h;
    Board b(h);
    TEST_ASSERT_FALSE(b.qwiicPower());
    b.setQwiicPower(true);
    TEST_ASSERT_TRUE(b.qwiicPower());
    TEST_ASSERT_TRUE(h.level[BOARD_PIN_QWIIC_EN]);
    b.setQwiicPower(false);
    TEST_ASSERT_FALSE(h.level[BOARD_PIN_QWIIC_EN]);
}

void test_warnings() {
    MockHal h;
    h.adc[BOARD_PIN_ADC_ID] = BOARD_STRAP_MARINE_MV;
    Board b(h);
    b.detect();
    TEST_ASSERT_EQUAL(0, (int)b.warnings(false, false, 0, false).size());
    TEST_ASSERT_EQUAL(1, (int)b.warnings(true, false, 0, false).size());   // marine + TERM on
    TEST_ASSERT_EQUAL(1, (int)b.warnings(false, false, 100, false).size());
    TEST_ASSERT_EQUAL(1, (int)b.warnings(false, false, 255, true).size());

    MockHal h2;
    h2.adc[BOARD_PIN_ADC_ID] = 0;
    Board u(h2);
    u.detect();
    TEST_ASSERT_EQUAL(2, (int)u.warnings(false, true, 0, false).size()); // unknown + TX-EN on
}

void test_obd_sleep_decision() {
    // Comparator woke us but the ADC says the engine is not running.
    auto d = obdSleepDecision(true, 12.9f);
    TEST_ASSERT_FALSE(d.stayAwake);
    TEST_ASSERT_FALSE(d.armExt1);       // GPIO12 already low: timer wake + poll
    d = obdSleepDecision(true, 13.6f);
    TEST_ASSERT_TRUE(d.stayAwake);
    d = obdSleepDecision(false, 12.4f);
    TEST_ASSERT_FALSE(d.stayAwake);
    TEST_ASSERT_TRUE(d.armExt1);
    d = obdSleepDecision(true, 13.0f, 12.8f);   // configurable threshold
    TEST_ASSERT_TRUE(d.stayAwake);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 13.2f, BOARD_OBD_WAKE_MIN_VIN);
}

// ---------------------------------------------------------------------------
// I2C recovery: wired-AND bus model with a slave that holds SDA low until it
// has seen `stuckClocks` SCL falling edges.
// ---------------------------------------------------------------------------
class MockI2CBus : public IOpenDrainPins {
public:
    static constexpr int SDA = 8, SCL = 9;
    bool masterSdaLow = false, masterSclLow = false;
    int  stuckClocks = 0;
    bool sclHeldBySlave = false;
    int  fallingEdges = 0;
    std::vector<std::string> trace;   // "S0"/"S1"/"C0"/"C1" line transitions

    bool sda() const { return !masterSdaLow && !(fallingEdges < stuckClocks); }
    bool scl() const { return !masterSclLow && !sclHeldBySlave; }

    void set(int pin, bool low) {
        const bool before[2] = {sda(), scl()};
        if (pin == SDA) masterSdaLow = low;
        if (pin == SCL) {
            if (low && !masterSclLow && scl()) ++fallingEdges;
            masterSclLow = low;
        }
        if (sda() != before[0]) trace.push_back(sda() ? "S1" : "S0");
        if (scl() != before[1]) trace.push_back(scl() ? "C1" : "C0");
    }
    void release(int pin) override { set(pin, false); }
    void driveLow(int pin) override { set(pin, true); }
    bool read(int pin) override { return pin == SDA ? sda() : scl(); }
    void delayUs(uint32_t) override {}
};

void test_i2c_recovery_frees_stuck_sda_and_sends_stop() {
    MockI2CBus bus;
    bus.stuckClocks = 5;
    auto r = recoverI2CBus(bus, MockI2CBus::SDA, MockI2CBus::SCL);
    TEST_ASSERT_TRUE(r.sdaStuckBefore);
    TEST_ASSERT_FALSE(r.sclStuck);
    TEST_ASSERT_EQUAL(9, r.clocks);
    TEST_ASSERT_TRUE(r.busFree);
    // Ends with a STOP: SDA rises while SCL is high.
    const auto& t = bus.trace;
    TEST_ASSERT_TRUE(t.size() >= 2);
    TEST_ASSERT_EQUAL_STRING("C1", t[t.size() - 2].c_str());
    TEST_ASSERT_EQUAL_STRING("S1", t[t.size() - 1].c_str());
}

void test_i2c_recovery_idle_bus() {
    MockI2CBus bus;
    auto r = recoverI2CBus(bus, MockI2CBus::SDA, MockI2CBus::SCL);
    TEST_ASSERT_FALSE(r.sdaStuckBefore);
    TEST_ASSERT_EQUAL(9, r.clocks);
    TEST_ASSERT_TRUE(r.busFree);
}

void test_i2c_recovery_scl_held_low() {
    MockI2CBus bus;
    bus.sclHeldBySlave = true;
    auto r = recoverI2CBus(bus, MockI2CBus::SDA, MockI2CBus::SCL);
    TEST_ASSERT_TRUE(r.sclStuck);
    TEST_ASSERT_EQUAL(0, r.clocks);
    TEST_ASSERT_FALSE(r.busFree);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_generated_header_matches_hardware_review);
    RUN_TEST(test_bands_are_ordered_and_disjoint);
    RUN_TEST(test_classify_nominal_values);
    RUN_TEST(test_classify_monte_carlo_extremes);
    RUN_TEST(test_classify_unknown);
    RUN_TEST(test_capabilities_per_variant);
    RUN_TEST(test_unknown_gets_safe_defaults);
    RUN_TEST(test_detect_waits_for_strap_settle);
    RUN_TEST(test_detect_late_boot_does_not_wait);
    RUN_TEST(test_vin_sequence_and_ratio);
    RUN_TEST(test_switches_read_low_as_on);
    RUN_TEST(test_qwiic_power);
    RUN_TEST(test_warnings);
    RUN_TEST(test_obd_sleep_decision);
    RUN_TEST(test_i2c_recovery_frees_stuck_sda_and_sends_stop);
    RUN_TEST(test_i2c_recovery_idle_bus);
    RUN_TEST(test_i2c_recovery_scl_held_low);
    return UNITY_END();
}
