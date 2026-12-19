// test_power_policy.cpp
// PowerPolicy: deep-sleep decisions for the OBD dongle (USB, charging, engine
// off, low battery, wake-loop guard) and runtime mode parsing.

#include <unity.h>
#include "PowerPolicy.h"

using namespace mcp::power;

static Config obdCfg() {
    Config c;
    c.sleep = SleepPolicy::Auto;
    return c;
}

static Inputs at(uint32_t now, float vin) {
    Inputs in;
    in.now = now;
    in.vin = vin;
    in.vinValid = true;
    return in;
}

// Run tick() once a second from `from` to `to` (inclusive) at a fixed VIN.
static Plan run(Policy& p, uint32_t from, uint32_t to, float vin, Inputs base = Inputs()) {
    Plan last;
    for (uint32_t t = from; t <= to; t += 1000) {
        Inputs in = base;
        in.now = t;
        in.vin = vin;
        in.vinValid = true;
        last = p.tick(in);
        if (last.sleep) return last;
    }
    return last;
}

void setUp() {}
void tearDown() {}

void test_mode_names_round_trip() {
    Mode m;
    TEST_ASSERT_TRUE(parseMode("low", m));
    TEST_ASSERT_TRUE(m == Mode::Low);
    TEST_ASSERT_TRUE(parseMode("performance", m));
    TEST_ASSERT_EQUAL_STRING("performance", modeName(m));
    TEST_ASSERT_FALSE(parseMode("turbo", m));
    TEST_ASSERT_FALSE(parseMode(nullptr, m));
}

void test_sanitize_clamps() {
    Config c;
    c.lowBatteryVin = 14.0f;      // above charging
    c.pollMs = 10;
    TEST_ASSERT_FALSE(c.sanitize());
    TEST_ASSERT_TRUE(c.lowBatteryVin < c.chargingVin);
    TEST_ASSERT_EQUAL_UINT32(60000, c.pollMs);
}

void test_never_sleeps_without_comparator() {
    Policy p(obdCfg());
    Retained r;
    p.begin(false, WakeCause::PowerOn, r, 0);
    TEST_ASSERT_FALSE(run(p, 1000, 3600000, 12.4f).sleep);
}

void test_never_sleeps_with_policy_never() {
    Config c = obdCfg();
    c.sleep = SleepPolicy::Never;
    Policy p(c);
    Retained r;
    p.begin(true, WakeCause::PowerOn, r, 0);
    TEST_ASSERT_FALSE(run(p, 1000, 3600000, 12.4f).sleep);
}

void test_usb_only_never_sleeps() {
    Policy p(obdCfg());
    Retained r;
    p.begin(true, WakeCause::PowerOn, r, 0);
    TEST_ASSERT_FALSE(run(p, 1000, 3600000, 0.3f).sleep);
}

void test_usb_host_blocks_sleep() {
    Policy p(obdCfg());
    Retained r;
    p.begin(true, WakeCause::PowerOn, r, 0);
    Inputs base;
    base.usbHost = true;
    TEST_ASSERT_FALSE(run(p, 1000, 3600000, 12.4f, base).sleep);
}

void test_charging_keeps_awake() {
    Policy p(obdCfg());
    Retained r;
    p.begin(true, WakeCause::PowerOn, r, 0);
    TEST_ASSERT_FALSE(run(p, 1000, 3600000, 14.2f).sleep);
}

void test_engine_off_sleeps_after_idle_time() {
    Policy p(obdCfg());
    Retained r;
    p.begin(true, WakeCause::PowerOn, r, 0);
    Plan pl = run(p, 1000, 1000 + 5 * 60 * 1000 - 2000, 12.5f);
    TEST_ASSERT_FALSE(pl.sleep);
    pl = run(p, 1000 + 5 * 60 * 1000, 1000 + 5 * 60 * 1000 + 5000, 12.5f);
    TEST_ASSERT_TRUE(pl.sleep);
    TEST_ASSERT_TRUE(pl.reason == Reason::EngineOff);
    TEST_ASSERT_TRUE(pl.armComparator);
    TEST_ASSERT_TRUE(pl.armCan);
    TEST_ASSERT_EQUAL_UINT32(30u * 60u * 1000u, pl.timerMs);
}

void test_can_traffic_and_clients_delay_sleep() {
    Policy p(obdCfg());
    Retained r;
    p.begin(true, WakeCause::PowerOn, r, 0);
    run(p, 1000, 400000, 12.5f);                         // past the idle time...
    Inputs in = at(401000, 12.5f);
    in.lastCanRxMs = 390000;                             // ...but CAN talked 11 s ago
    TEST_ASSERT_FALSE(p.tick(in).sleep);
    in.lastCanRxMs = 300000;
    in.lastClientMs = 400500;                            // a client just asked something
    TEST_ASSERT_FALSE(p.tick(in).sleep);
    in.now = 400500 + 60000;
    TEST_ASSERT_TRUE(p.tick(in).sleep);
}

void test_wake_by_timer_uses_short_grace() {
    Policy p(obdCfg());
    Retained r;
    r.reset();
    p.begin(true, WakeCause::Timer, r, 0);
    Plan pl = run(p, 1000, 120000, 12.5f);
    TEST_ASSERT_TRUE(pl.sleep);                          // after ~60 s, not 5 min
}

void test_comparator_stuck_low_uses_timer_only() {
    Policy p(obdCfg());
    Retained r;
    p.begin(true, WakeCause::PowerOn, r, 0);
    Inputs base;
    base.wakePinLow = true;                              // comparator says charging, ADC says 12.9 V
    Plan pl = run(p, 1000, 400000, 12.9f, base);
    TEST_ASSERT_TRUE(pl.sleep);
    TEST_ASSERT_FALSE(pl.armComparator);
    TEST_ASSERT_TRUE(pl.timerMs > 0);
}

void test_low_battery_sleeps_soon_and_ignores_can() {
    Policy p(obdCfg());
    Retained r;
    p.begin(true, WakeCause::PowerOn, r, 0);
    Inputs base;
    base.lastClientMs = 0;
    Plan pl = run(p, 1000, 70000, 11.5f, base);
    TEST_ASSERT_TRUE(pl.sleep);
    TEST_ASSERT_TRUE(pl.reason == Reason::LowBattery);
    TEST_ASSERT_FALSE(pl.armCan);
    TEST_ASSERT_TRUE(pl.armComparator);
}

void test_low_battery_overrides_client_and_can() {
    Policy p(obdCfg());
    Retained r;
    p.begin(true, WakeCause::PowerOn, r, 0);
    Plan pl;
    for (uint32_t t = 1000; t <= 70000 && !pl.sleep; t += 1000) {
        Inputs in = at(t, 11.5f);
        in.lastCanRxMs = t;
        in.lastClientMs = t;
        pl = p.tick(in);
    }
    TEST_ASSERT_TRUE(pl.sleep);
    TEST_ASSERT_TRUE(pl.reason == Reason::LowBattery);
}

void test_wake_loop_guard_disarms_can() {
    Retained r;
    r.reset();
    Config c = obdCfg();
    for (int wake = 1; wake <= 3; ++wake) {
        Policy p(c);
        p.begin(true, WakeCause::Can, r, 0);
        Plan pl = run(p, 1000, 200000, 12.5f);
        TEST_ASSERT_TRUE(pl.sleep);
        if (wake < 3) TEST_ASSERT_TRUE(pl.armCan);
        else          TEST_ASSERT_FALSE(pl.armCan);     // third quiet CAN wake in a row
        TEST_ASSERT_TRUE(pl.armComparator);
        p.noteSleeping(pl);
    }
    TEST_ASSERT_EQUAL_UINT8(3, r.quietCanWakes);
    // Engine start (comparator wake + charging) resets the guard.
    Policy p(c);
    p.begin(true, WakeCause::Comparator, r, 0);
    p.tick(at(1000, 14.1f));
    TEST_ASSERT_EQUAL_UINT8(0, r.quietCanWakes);
    Plan pl = run(p, 2000, 400000, 12.5f);
    TEST_ASSERT_TRUE(pl.armCan);
}

void test_client_resets_wake_loop_guard() {
    Retained r;
    r.reset();
    r.quietCanWakes = 5;
    Policy p(obdCfg());
    p.begin(true, WakeCause::Can, r, 0);
    Inputs in = at(1000, 12.5f);
    in.lastClientMs = 900;
    p.tick(in);
    TEST_ASSERT_EQUAL_UINT8(0, r.quietCanWakes);
}

void test_invalid_retained_is_reset() {
    Retained r;
    r.magic = 0xdeadbeef;
    r.quietCanWakes = 9;
    Policy p(obdCfg());
    p.begin(true, WakeCause::PowerOn, r, 0);
    TEST_ASSERT_TRUE(r.valid());
    TEST_ASSERT_EQUAL_UINT8(0, r.quietCanWakes);
}

void test_status_json() {
    Policy p(obdCfg());
    Retained r;
    p.begin(true, WakeCause::Comparator, r, 0);
    Inputs in = at(5000, 12.53f);
    p.tick(in);
    JsonDocument doc;
    p.toJson(doc.to<JsonObject>(), in);
    TEST_ASSERT_EQUAL_STRING("vinComparator", doc["wakeCause"]);
    TEST_ASSERT_EQUAL_STRING("vin", doc["source"]);
    TEST_ASSERT_EQUAL_STRING("auto", doc["sleep"]);
    TEST_ASSERT_EQUAL_STRING("engine off, waiting", doc["state"]);
    TEST_ASSERT_TRUE(doc["sleepInMs"].as<uint32_t>() > 0);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 12.53f, doc["vin"].as<float>());
}

static Retained sleptWith(Reason reason, bool armCan) {
    Retained r;
    r.reset();
    r.lastReason = static_cast<uint8_t>(reason);
    r.lastArmCan = armCan ? 1 : 0;
    return r;
}

void test_timer_recheck_goes_back_to_sleep() {
    Retained r = sleptWith(Reason::EngineOff, true);
    const Plan p = Policy::timerRecheck(obdCfg(), r, 12.5f, true, false, false);
    TEST_ASSERT_TRUE(p.sleep);
    TEST_ASSERT_TRUE(p.armComparator);
    TEST_ASSERT_TRUE(p.armCan);
    TEST_ASSERT_EQUAL_UINT32(obdCfg().pollMs, p.timerMs);
    TEST_ASSERT_EQUAL_UINT32(1, r.timerRechecks);
    TEST_ASSERT_EQUAL_UINT32(1, r.sleeps);
}

void test_timer_recheck_keeps_can_disarmed() {
    Retained r = sleptWith(Reason::EngineOff, false);   // wake-loop guard tripped
    TEST_ASSERT_FALSE(Policy::timerRecheck(obdCfg(), r, 12.5f, true, false, false).armCan);
    Retained lb = sleptWith(Reason::LowBattery, true);
    const Plan p = Policy::timerRecheck(obdCfg(), lb, 11.5f, true, false, false);
    TEST_ASSERT_TRUE(p.sleep);
    TEST_ASSERT_TRUE(p.reason == Reason::LowBattery);
    TEST_ASSERT_FALSE(p.armCan);
}

void test_timer_recheck_boots_when_anything_changed() {
    Config never = obdCfg();
    never.sleep = SleepPolicy::Never;
    Retained r = sleptWith(Reason::EngineOff, true);
    TEST_ASSERT_FALSE(Policy::timerRecheck(obdCfg(), r, 13.6f, true, false, false).sleep);  // charging
    TEST_ASSERT_FALSE(Policy::timerRecheck(obdCfg(), r, 12.5f, true, true, false).sleep);   // comparator low
    TEST_ASSERT_FALSE(Policy::timerRecheck(obdCfg(), r, 12.5f, true, false, true).sleep);   // USB host
    TEST_ASSERT_FALSE(Policy::timerRecheck(obdCfg(), r, 4.8f, true, false, false).sleep);   // USB power only
    TEST_ASSERT_FALSE(Policy::timerRecheck(obdCfg(), r, 12.5f, false, false, false).sleep); // no sample
    TEST_ASSERT_FALSE(Policy::timerRecheck(never, r, 12.5f, true, false, false).sleep);     // sleep off
    Retained bad;                                                                            // lost RTC state
    TEST_ASSERT_FALSE(Policy::timerRecheck(obdCfg(), bad, 12.5f, true, false, false).sleep);
    TEST_ASSERT_EQUAL_UINT32(0, r.timerRechecks);
}

void test_note_sleeping_records_can_arm() {
    Policy p(obdCfg());
    Retained r;
    r.reset();
    p.begin(true, WakeCause::PowerOn, r, 0);
    Plan plan;
    plan.sleep = true;
    plan.armCan = true;
    plan.reason = Reason::EngineOff;
    p.noteSleeping(plan);
    TEST_ASSERT_EQUAL_UINT8(1, r.lastArmCan);
    plan.armCan = false;
    p.noteSleeping(plan);
    TEST_ASSERT_EQUAL_UINT8(0, r.lastArmCan);
}


int main() {
    UNITY_BEGIN();
    RUN_TEST(test_mode_names_round_trip);
    RUN_TEST(test_sanitize_clamps);
    RUN_TEST(test_never_sleeps_without_comparator);
    RUN_TEST(test_never_sleeps_with_policy_never);
    RUN_TEST(test_usb_only_never_sleeps);
    RUN_TEST(test_usb_host_blocks_sleep);
    RUN_TEST(test_charging_keeps_awake);
    RUN_TEST(test_engine_off_sleeps_after_idle_time);
    RUN_TEST(test_can_traffic_and_clients_delay_sleep);
    RUN_TEST(test_wake_by_timer_uses_short_grace);
    RUN_TEST(test_comparator_stuck_low_uses_timer_only);
    RUN_TEST(test_low_battery_sleeps_soon_and_ignores_can);
    RUN_TEST(test_low_battery_overrides_client_and_can);
    RUN_TEST(test_wake_loop_guard_disarms_can);
    RUN_TEST(test_client_resets_wake_loop_guard);
    RUN_TEST(test_invalid_retained_is_reset);
    RUN_TEST(test_status_json);
    RUN_TEST(test_timer_recheck_goes_back_to_sleep);
    RUN_TEST(test_timer_recheck_keeps_can_disarmed);
    RUN_TEST(test_timer_recheck_boots_when_anything_changed);
    RUN_TEST(test_note_sleeping_records_can_arm);
    return UNITY_END();
}
