// test_serial_bus.cpp
// SerialBus: line assembly, NMEA filtering into the sink, overlong lines,
// capture, configuration apply, write path.

#include <unity.h>
#include "SerialBus.h"
#include <cstring>
#include <string>
#include <vector>

using namespace mcp;
using namespace mcp::serial;

class MockSerialDriver : public ISerialDriver {
public:
    std::vector<Config> begins;
    int ends = 0;
    std::string in;
    std::string out;

    bool begin(const Config& c) override { begins.push_back(c); return true; }
    void end() override { ++ends; }
    bool available() override { return !in.empty(); }
    int read() override {
        if (in.empty()) return -1;
        int c = static_cast<unsigned char>(in[0]);
        in.erase(0, 1);
        return c;
    }
    size_t readBytes(char* buf, size_t len) override {
        size_t n = in.size() < len ? in.size() : len;
        in.copy(buf, n);
        in.erase(0, n);
        return n;
    }
    void flush() override {}
    size_t write(const char* d, size_t len) override { out.append(d, len); return len; }
};

void setUp() {}
void tearDown() {}

static const char* GGA = "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47";

void test_default_config_is_4800_no_inversion() {
    Config c;
    TEST_ASSERT_EQUAL_UINT32(4800, c.baud);
    TEST_ASSERT_FALSE(c.invertRx);
    TEST_ASSERT_FALSE(c.invertTx);
}

void test_first_service_begins_port() {
    MockSerialDriver d;
    SerialBus bus(d);
    bus.service();
    TEST_ASSERT_EQUAL(1, (int)d.begins.size());
    TEST_ASSERT_EQUAL_UINT32(4800, d.begins[0].baud);
    TEST_ASSERT_TRUE(bus.status().running);
}

void test_lines_to_sink_crlf() {
    MockSerialDriver d;
    SerialBus bus(d);
    std::vector<std::string> got;
    bus.setSink([&](const std::string& l) { got.push_back(l); });
    bus.service();
    d.in = std::string(GGA) + "\r\n!AIVDM,1,1,,A,13aEOK?P00PD2wVMdLDRhgvL289?,0*26\r\n";
    bus.service();
    TEST_ASSERT_EQUAL(2, (int)got.size());
    TEST_ASSERT_EQUAL_STRING(GGA, got[0].c_str());
    TEST_ASSERT_EQUAL('!', got[1][0]);
    TEST_ASSERT_EQUAL_UINT32(2, bus.status().nmeaLines);
}

void test_partial_lines_across_reads() {
    MockSerialDriver d;
    SerialBus bus(d);
    std::vector<std::string> got;
    bus.setSink([&](const std::string& l) { got.push_back(l); });
    bus.service();
    std::string s = std::string(GGA) + "\n";
    bus.feed(s.data(), 10);
    TEST_ASSERT_EQUAL(0, (int)got.size());
    bus.feed(s.data() + 10, s.size() - 10);
    TEST_ASSERT_EQUAL(1, (int)got.size());
    TEST_ASSERT_EQUAL_STRING(GGA, got[0].c_str());
}

void test_non_nmea_lines_counted_not_stored() {
    MockSerialDriver d;
    SerialBus bus(d);
    int sunk = 0;
    bus.setSink([&](const std::string&) { ++sunk; });
    bus.service();
    TEST_ASSERT_TRUE(bus.beginCapture(10));
    const char* in = "hello\r\n\r\n$GPRMC,x\n";
    bus.feed(in, strlen(in));
    TEST_ASSERT_EQUAL(1, sunk);
    auto st = bus.status();
    TEST_ASSERT_EQUAL_UINT32(2, st.lines);         // empty lines ignored
    TEST_ASSERT_EQUAL_UINT32(1, st.otherLines);
    auto cap = bus.endCapture();
    TEST_ASSERT_EQUAL(2, (int)cap.size());         // capture keeps everything
}

void test_overlong_line_dropped_whole() {
    MockSerialDriver d;
    SerialBus bus(d);
    std::vector<std::string> got;
    bus.setSink([&](const std::string& l) { got.push_back(l); });
    bus.service();
    std::string junk = "$" + std::string(SerialBus::MAX_LINE + 20, 'A') + "\n" + GGA + "\n";
    bus.feed(junk.data(), junk.size());
    TEST_ASSERT_EQUAL(1, (int)got.size());
    TEST_ASSERT_EQUAL_STRING(GGA, got[0].c_str());
    TEST_ASSERT_EQUAL_UINT32(1, bus.status().overlong);
}

void test_capture_cap_and_exclusive() {
    MockSerialDriver d;
    SerialBus bus(d);
    bus.service();
    TEST_ASSERT_TRUE(bus.beginCapture(1));
    TEST_ASSERT_FALSE(bus.beginCapture(1));
    const char* in = "$A\n$B\n";
    bus.feed(in, strlen(in));
    auto cap = bus.endCapture();
    TEST_ASSERT_EQUAL(1, (int)cap.size());
    TEST_ASSERT_EQUAL_STRING("$A", cap[0].c_str());
}

void test_reconfigure_restarts_port() {
    MockSerialDriver d;
    SerialBus bus(d);
    bus.service();
    Config c; c.baud = 38400; c.invertRx = true;
    TEST_ASSERT_TRUE(bus.requestConfig(c));
    bus.service();
    TEST_ASSERT_EQUAL(1, d.ends);
    TEST_ASSERT_EQUAL_UINT32(38400, d.begins.back().baud);
    TEST_ASSERT_TRUE(d.begins.back().invertRx);
    TEST_ASSERT_FALSE(d.begins.back().invertTx);
    Config bad; bad.baud = 300;
    TEST_ASSERT_FALSE(bus.requestConfig(bad));
}

void test_unavailable_port_never_started() {
    MockSerialDriver d;
    SerialBus bus(d);
    bus.setAvailable(false);
    bus.service();
    TEST_ASSERT_EQUAL(0, (int)d.begins.size());
    TEST_ASSERT_FALSE(bus.status().available);
    TEST_ASSERT_FALSE(bus.write("x"));
}

void test_write_goes_to_driver() {
    MockSerialDriver d;
    SerialBus bus(d);
    TEST_ASSERT_FALSE(bus.write("$X\r\n"));       // not started yet
    bus.service();
    TEST_ASSERT_TRUE(bus.write("$X\r\n"));
    TEST_ASSERT_EQUAL_STRING("$X\r\n", d.out.c_str());
    TEST_ASSERT_EQUAL_UINT32(4, bus.status().txBytes);
}

void test_lines_to_result() {
    std::vector<std::string> l = {GGA, "garbage"};
    auto p = linesToResult(l, ParseMode::PARSED, 50);
    TEST_ASSERT_EQUAL(2, (int)p.linesReceived);
    TEST_ASSERT_EQUAL(2, (int)p.parsedNMEA.size());
    TEST_ASSERT_TRUE(p.parsedNMEA[0].valid);
    TEST_ASSERT_TRUE(p.parsedNMEA[0].hasPosition);
    auto r = linesToResult(l, ParseMode::RAW, 50);
    TEST_ASSERT_EQUAL(2, (int)r.rawLines.size());
}

void test_status_json() {
    MockSerialDriver d;
    SerialBus bus(d);
    bus.service();
    JsonDocument a, b;
    bus.status().toJson(a.to<JsonObject>(), false);
    bus.status().toJson(b.to<JsonObject>(), true);
    TEST_ASSERT_EQUAL(4800, a["baud"].as<int>());
    TEST_ASSERT_TRUE(a["lines"].isNull());
    TEST_ASSERT_EQUAL(0, b["lines"].as<int>());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_default_config_is_4800_no_inversion);
    RUN_TEST(test_first_service_begins_port);
    RUN_TEST(test_lines_to_sink_crlf);
    RUN_TEST(test_partial_lines_across_reads);
    RUN_TEST(test_non_nmea_lines_counted_not_stored);
    RUN_TEST(test_overlong_line_dropped_whole);
    RUN_TEST(test_capture_cap_and_exclusive);
    RUN_TEST(test_reconfigure_restarts_port);
    RUN_TEST(test_unavailable_port_never_started);
    RUN_TEST(test_write_goes_to_driver);
    RUN_TEST(test_lines_to_result);
    RUN_TEST(test_status_json);
    return UNITY_END();
}
