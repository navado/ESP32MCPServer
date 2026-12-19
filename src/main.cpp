#include "board_config.h"
#include <Arduino.h>
#include <LittleFS.h>
#include <Wire.h>
#include "McpNetworkManager.h"
#include "MCPServer.h"
#include "SensorManager.h"
#include "I2CInterface.h"
#include "MetricsSystem.h"
#include "DiscoveryManager.h"
#include "BusHistory.h"
#include "OTAManager.h"
#include "BLEScannerCore.h"   // BLE result types, also used by boards without BLE
#include "BLEGattCore.h"
#include "BLESecurityCore.h"
#if BOARD_HAS_BLE
#include "BLEScanner.h"
#endif
#include "MemoryPlan.h"
#include "FeatureModel.h"
#include "AuthPolicy.h"
#include "McpHttpTransport.h"
#include "McpTools.h"
#include "CanBus.h"
#include "SerialBus.h"
#include "BoardInfo.h"
#include "BoardEsp32.h"
#include "TwaiCanPort.h"
#include "UartBusPort.h"
#include "PowerManager.h"
#if MCP_TLS
#include "McpTlsServer.h"
#include "TlsIdentity.h"
#endif
#include <Preferences.h>
#include <esp_random.h>

// MCP authentication is OFF unless configured: NVS "security"/"auth" (set
// with the serial console command `auth on`) or, when that key is absent,
// this build default.  -D MCP_AUTH_DEFAULT=1 ships boards with auth on.
#ifndef MCP_AUTH_DEFAULT
#define MCP_AUTH_DEFAULT 0
#endif
// Resource limits for the MCP WebSocket (the library itself allows at most
// WEBSOCKETS_SERVER_CLIENT_MAX = 5 sockets).
#ifndef MCP_MAX_CLIENTS
#define MCP_MAX_CLIENTS 4
#endif
#ifndef MCP_RATE_BURST
#define MCP_RATE_BURST 20       // requests
#endif
#ifndef MCP_RATE_PER_SEC
#define MCP_RATE_PER_SEC 10     // sustained requests per second per client
#endif

#ifndef BOARD_BUS_HISTORY_HEAP_CAP
#define BOARD_BUS_HISTORY_HEAP_CAP 0
#endif

#ifdef BOARD_ESP32MCP_BOARD
#include <sdkconfig.h>
// OBD cranking dips VIN: the brownout detector must reset the chip cleanly
// (enabled in the Arduino core's prebuilt sdkconfig; never disabled here).
#if !defined(CONFIG_ESP32S3_BROWNOUT_DET) || !CONFIG_ESP32S3_BROWNOUT_DET
#error "ESP32MCPBoard needs the brownout detector (CONFIG_ESP32S3_BROWNOUT_DET)"
#endif
#endif

// ---------------------------------------------------------------------------
// Minimal ESP32 I2C implementation (wraps Arduino Wire library)
// ---------------------------------------------------------------------------
#include "I2CInterface.h"

class ESP32I2CInterface : public mcp::I2CInterface {
public:
    bool begin(int sda = -1, int scl = -1, uint32_t freq = 100000) override {
        sda_ = sda; scl_ = scl; freq_ = freq;
        if (sda >= 0 && scl >= 0) return Wire.begin(sda, scl, freq);
        return Wire.begin();
    }
    // Free a bus held by a slave stuck mid-byte (9 SCL clocks + STOP), then
    // restart the controller.  Runs before every scan.
    mcp::board::I2CRecovery recoverBus() {
        mcp::board::I2CRecovery r;
        if (sda_ < 0 || scl_ < 0) return r;
        Wire.end();
        mcp::board::Esp32OpenDrainPins pins;
        r = mcp::board::recoverI2CBus(pins, sda_, scl_);
        Wire.begin(sda_, scl_, freq_);
        return r;
    }
    // Stop the controller and float both lines (no internal pull-ups), so
    // nothing back-powers devices on a switched-off Qwiic rail.
    void releaseLines() {
        if (sda_ < 0 || scl_ < 0) return;
        Wire.end();
        pinMode(sda_, INPUT);
        pinMode(scl_, INPUT);
    }
    bool devicePresent(uint8_t address) override {
        Wire.beginTransmission(address);
        return (Wire.endTransmission() == 0);
    }
    std::vector<uint8_t> scan() override {
        std::vector<uint8_t> found;
        for (uint8_t addr = 1; addr < 127; ++addr) {
            if (devicePresent(addr)) found.push_back(addr);
        }
        return found;
    }
    bool writeReg8(uint8_t addr, uint8_t reg, uint8_t val) override {
        Wire.beginTransmission(addr);
        Wire.write(reg); Wire.write(val);
        return (Wire.endTransmission() == 0);
    }
    bool writeReg16(uint8_t addr, uint8_t reg, uint16_t val) override {
        Wire.beginTransmission(addr);
        Wire.write(reg); Wire.write(val >> 8); Wire.write(val & 0xFF);
        return (Wire.endTransmission() == 0);
    }
    uint8_t readReg8(uint8_t addr, uint8_t reg) override {
        Wire.beginTransmission(addr); Wire.write(reg); Wire.endTransmission(false);
        Wire.requestFrom(addr, (uint8_t)1);
        return Wire.available() ? Wire.read() : 0;
    }
    int16_t readReg16s(uint8_t addr, uint8_t reg) override {
        Wire.beginTransmission(addr); Wire.write(reg); Wire.endTransmission(false);
        Wire.requestFrom(addr, (uint8_t)2);
        uint8_t hi = Wire.available() ? Wire.read() : 0;
        uint8_t lo = Wire.available() ? Wire.read() : 0;
        return static_cast<int16_t>((hi << 8) | lo);
    }
    uint16_t readReg16u(uint8_t addr, uint8_t reg) override {
        return static_cast<uint16_t>(readReg16s(addr, reg));
    }
    bool readBytes(uint8_t addr, uint8_t reg, uint8_t* buf, size_t len) override {
        Wire.beginTransmission(addr); Wire.write(reg); Wire.endTransmission(false);
        Wire.requestFrom(addr, (uint8_t)len);
        for (size_t i = 0; i < len; ++i) buf[i] = Wire.available() ? Wire.read() : 0;
        return true;
    }
    bool writeBytes(uint8_t addr, uint8_t reg, const uint8_t* buf, size_t len) override {
        Wire.beginTransmission(addr); Wire.write(reg);
        for (size_t i = 0; i < len; ++i) Wire.write(buf[i]);
        return (Wire.endTransmission() == 0);
    }
    bool sendCommand(uint8_t addr, uint8_t cmd) override {
        Wire.beginTransmission(addr); Wire.write(cmd);
        return (Wire.endTransmission() == 0);
    }
    size_t readRaw(uint8_t addr, uint8_t* buf, size_t len) override {
        Wire.requestFrom(addr, (uint8_t)len);
        size_t n = 0;
        while (Wire.available() && n < len) buf[n++] = Wire.read();
        return n;
    }
    void delayMs(uint32_t ms) override { delay(ms); }
private:
    int sda_ = -1, scl_ = -1;
    uint32_t freq_ = 100000;
};

using namespace mcp;

// ---------------------------------------------------------------------------
// Helper: convert the SensorManager device list to DiscoverySensorInfo
// so DiscoveryManager can include them in capability announcements.
// ---------------------------------------------------------------------------
static std::vector<DiscoverySensorInfo>
makeDiscoverySensors(const std::vector<mcp::I2CDevice>& devs) {
    std::vector<DiscoverySensorInfo> result;
    for (const auto& dev : devs) {
        if (!dev.supported) continue;  // skip unrecognised addresses
        DiscoverySensorInfo si;
        // Construct the same id format used by SensorManager: name_0xNN (lowercase)
        char addrBuf[8];
        snprintf(addrBuf, sizeof(addrBuf), "0x%02x", dev.address);
        std::string lower = dev.name;
        for (char& c : lower) c = static_cast<char>(tolower(c));
        si.id         = lower + "_" + addrBuf;
        si.type       = dev.name;
        si.address    = dev.address;
        si.parameters = dev.parameters;
        result.push_back(si);
    }
    return result;
}

// Global instances
McpNetworkManager    networkManager;
MCPServer         mcpServer;
ESP32I2CInterface i2cBus;
SensorManager*    sensorManager = nullptr;
DiscoveryManager  discoveryManager;
OTAManager        otaManager;
mcp::McpHttpTransport mcpHttp(mcpServer);   // Streamable HTTP at /mcp (port 80)
#if MCP_TLS
// https://<device>/mcp and wss://<device>/ws on port 443 (issue #23).
mcp::McpTlsServer  mcpTls(mcpServer, mcpHttp);
static std::string tlsCertPem;          // served at http://<device>/tls.pem
static std::string tlsFingerprint;
static mcp::auth::Credentials tlsCreds;   // set in setup(), used by startTls()
#endif
#if BOARD_HAS_BLE
mcp::BLEScanner   bleScanner;
#endif

// Feature/state model (issue #15) and the boot-time memory plan it reports.
mcp::features::FeatureRegistry featureRegistry;
mcp::mem::MemoryPlan           memoryPlan;
static const char* const FEATURES_URI = "device://features";

// --- Buses (M0) and ESP32MCPBoard support (M1) ---
// One task per bus owns its driver; MCP handlers only queue configuration,
// read status and capture live traffic (see CanBus.h / SerialBus.h).
#ifdef BOARD_PIN_CAN_STB
#define BUS_CAN_STB_PIN BOARD_PIN_CAN_STB
#else
#define BUS_CAN_STB_PIN -1
#endif
#if BOARD_HAS_CAN
mcp::TwaiCanPort      twaiPort(BOARD_CAN_TX, BOARD_CAN_RX, BUS_CAN_STB_PIN);
mcp::can::CanBus      canBus(twaiPort, [] { return static_cast<uint32_t>(millis()); });
#endif
#ifdef BOARD_PIN_UART1_DE
mcp::UartBusPort      uart1Port(Serial1, 1, BOARD_UART1_RX, BOARD_UART1_TX, BOARD_PIN_UART1_DE);
#else
mcp::UartBusPort      uart1Port(Serial1, 1, BOARD_UART1_RX, BOARD_UART1_TX);
#endif
mcp::serial::SerialBus serialBus(uart1Port);
static const char* const BUSES_NVS_NAMESPACE = "buses";
static constexpr uint32_t BUS_READ_MAX_MS = 5000;
#ifdef BOARD_ESP32MCP_BOARD
mcp::board::Esp32BoardHal boardHal;
mcp::board::Board         mcpBoard(boardHal);
#endif
mcp::PowerManager powerMgr;

#if !BOARD_HAS_BLE
static const char* const BLE_UNAVAILABLE_REASON =
    "not built for this board: on 4 MB flash the BLE stack cannot fit alongside "
    "the WebSocket server and OTA";
#endif

// ---------------------------------------------------------------------------
// MCP transport credentials (issue #12)
//
// NVS namespace "security": "auth" (u8: 1 = clients need a token; absent =
// MCP_AUTH_DEFAULT), "token" (full control), "ro_token" (read-only,
// optional).  When auth is on and no token is provisioned, a random 128-bit
// token is generated and printed on the serial console; afterwards it can be
// shown or rotated only from the serial console (physical access).
// ---------------------------------------------------------------------------
static const char* const SEC_NVS_NAMESPACE = "security";
static const char* const SEC_KEY_AUTH      = "auth";
static const char* const SEC_KEY_TOKEN     = "token";
static const char* const SEC_KEY_RO_TOKEN  = "ro_token";
static constexpr size_t  MIN_TOKEN_LEN     = 16;

static std::string newToken() {
    return mcp::auth::generateToken([]() { return esp_random(); }, 16);
}

static mcp::auth::Credentials loadMcpCredentials() {
    mcp::auth::Credentials c;
    Preferences prefs;
    prefs.begin(SEC_NVS_NAMESPACE, /*readOnly=*/false);
    c.required  = prefs.getUChar(SEC_KEY_AUTH, MCP_AUTH_DEFAULT ? 1 : 0) != 0;
    c.fullToken = prefs.getString(SEC_KEY_TOKEN, "").c_str();
    c.readToken = prefs.getString(SEC_KEY_RO_TOKEN, "").c_str();
    if (c.required && c.fullToken.empty()) {
        c.fullToken = newToken();
        prefs.putString(SEC_KEY_TOKEN, c.fullToken.c_str());
        Serial.println("[security] ==================================================");
        Serial.printf ("[security] Generated MCP access token: %s\n", c.fullToken.c_str());
        Serial.println("[security] Clients must send 'Authorization: Bearer <token>'");
        Serial.println("[security] or connect to ws://<device>:9000/?token=<token>.");
        Serial.println("[security] Type 'help' on this console to manage it.");
        Serial.println("[security] ==================================================");
    }
    prefs.end();
    if (c.required) {
        Serial.printf("[security] MCP authentication ON (read-only token %s)\n",
                      c.readToken.empty() ? "not set" : "set");
    } else {
        Serial.println("[security] MCP authentication OFF (default): any host on the "
                       "network can use this device. Type 'auth on' to require a token.");
    }
    return c;
}

static void storeSecret(const char* key, const std::string& value) {
    Preferences prefs;
    prefs.begin(SEC_NVS_NAMESPACE, false);
    if (value.empty()) prefs.remove(key);
    else               prefs.putString(key, value.c_str());
    prefs.end();
}

// Serial console commands.  Credential changes are persisted and applied by
// rebooting, so no task ever sees half-updated credentials.
static void handleSerialCommand(const String& line) {
    String cmd = line;
    cmd.trim();
    if (cmd.isEmpty()) return;
    auto rebootToApply = []() {
        Serial.println("[security] Saved. Rebooting to apply...");
        delay(200);
        ESP.restart();
    };
    if (cmd == "help") {
        Serial.println("Commands:");
        Serial.println("  auth status           is MCP authentication on?");
        Serial.println("  auth on               require a token (generated if none; reboots)");
        Serial.println("  auth off              accept clients without a token (reboots)");
        Serial.println("  token show            print the MCP tokens");
        Serial.println("  token rotate          new full-control token (reboots)");
        Serial.println("  token set <value>     set the full-control token, >= 16 chars (reboots)");
        Serial.println("  token ro rotate       new read-only token (reboots)");
        Serial.println("  token ro clear        remove the read-only token (reboots)");
        Serial.println("  ota show              print the OTA password");
        Serial.println("  ota rotate            new random OTA password (reboots)");
#if MCP_TLS
        Serial.println("  tls show              print the TLS certificate fingerprint and names");
        Serial.println("  tls rotate            new TLS key and certificate (reboots)");
#endif
        return;
    }
    if (cmd == "auth status") {
        Preferences prefs;
        prefs.begin(SEC_NVS_NAMESPACE, true);
        const bool on = prefs.getUChar(SEC_KEY_AUTH, MCP_AUTH_DEFAULT ? 1 : 0) != 0;
        prefs.end();
        Serial.printf("[security] MCP authentication %s\n", on ? "ON" : "OFF");
        return;
    }
    if (cmd == "auth on" || cmd == "auth off") {
        Preferences prefs;
        prefs.begin(SEC_NVS_NAMESPACE, false);
        prefs.putUChar(SEC_KEY_AUTH, cmd == "auth on" ? 1 : 0);
        prefs.end();
        rebootToApply();   // a token is generated (and printed) on boot if needed
        return;
    }
    if (cmd == "token show") {
        Preferences prefs;
        prefs.begin(SEC_NVS_NAMESPACE, true);
        String full = prefs.getString(SEC_KEY_TOKEN, "");
        String ro   = prefs.getString(SEC_KEY_RO_TOKEN, "");
        prefs.end();
        Serial.printf("[security] full-control token: %s\n", full.isEmpty() ? "(none)" : full.c_str());
        Serial.printf("[security] read-only token:    %s\n", ro.isEmpty() ? "(none)" : ro.c_str());
        return;
    }
    if (cmd == "token rotate") {
        std::string t = newToken();
        storeSecret(SEC_KEY_TOKEN, t);
        Serial.printf("[security] New full-control token: %s\n", t.c_str());
        rebootToApply();
        return;
    }
    if (cmd.startsWith("token set ")) {
        String v = cmd.substring(10);
        v.trim();
        if (v.length() < MIN_TOKEN_LEN || v.indexOf(' ') >= 0) {
            Serial.printf("[security] Token must be at least %u characters, no spaces.\n",
                          (unsigned)MIN_TOKEN_LEN);
            return;
        }
        storeSecret(SEC_KEY_TOKEN, v.c_str());
        rebootToApply();
        return;
    }
    if (cmd == "token ro rotate") {
        std::string t = newToken();
        storeSecret(SEC_KEY_RO_TOKEN, t);
        Serial.printf("[security] New read-only token: %s\n", t.c_str());
        rebootToApply();
        return;
    }
    if (cmd == "token ro clear") {
        storeSecret(SEC_KEY_RO_TOKEN, "");
        rebootToApply();
        return;
    }
    if (cmd == "ota show") {
        Serial.printf("[OTA] user: %s  password: %s\n", OTA_USERNAME, otaManager.getPassword().c_str());
        return;
    }
    if (cmd == "ota rotate") {
        String p = otaManager.rotatePassword();
        Serial.printf("[OTA] New password: %s\n", p.c_str());
        rebootToApply();
        return;
    }
#if MCP_TLS
    if (cmd == "tls show") {
        if (tlsFingerprint.empty()) {
            Serial.println("[TLS] not running (no network yet, or setup failed)");
        } else {
            Serial.printf("[TLS] SHA-256 fingerprint: %s\n", tlsFingerprint.c_str());
            Serial.println(tlsCertPem.c_str());
        }
        return;
    }
    if (cmd == "tls rotate") {
        mcp::tls::forgetIdentity();
        Serial.println("[TLS] Certificate removed; a new one is made on boot (new fingerprint).");
        rebootToApply();
        return;
    }
#endif
    Serial.printf("Unknown command '%s' (type 'help')\n", cmd.c_str());
}

#if BOARD_HAS_BLE
// Client that subscribed to BLE notifications (issue #14).  Values are
// pushed to it as notifications/ble/value when it is a WebSocket client;
// otherwise (HTTP session, disconnected) they wait for ble/notifications.
// The owner is pinned to the connection (generation), not just the reusable
// slot number, so a later client in the same slot never receives it.
static int      bleNotifyOwner = -1;
static uint32_t bleNotifyOwnerGen = 0;

static void pushBleNotifications() {
    if (bleNotifyOwner < 0) return;
    const uint8_t owner = static_cast<uint8_t>(bleNotifyOwner);
    if (mcpServer.clientGeneration(owner) != bleNotifyOwnerGen) {
        // The subscriber's connection is gone: forget it and discard values
        // queued for it rather than hand them to whoever connects next.
        // Also stop the peer notifying, so nothing more is queued for it.
        bleNotifyOwner = -1;
        bleNotifyOwnerGen = 0;
        std::string ignoredErr;
        for (uint16_t h : bleScanner.liveSubscriptions()) bleScanner.unsubscribe(h, ignoredErr);
        uint32_t ignored = 0;
        bleScanner.drainNotifications(ignored);
        return;
    }
    if (owner >= mcp::MCP_HTTP_CLIENT_BASE) return;  // HTTP sessions poll
    if (mcpServer.clientAccess(owner) != mcp::auth::Access::Full) return;
    if (!bleScanner.hasNotifications()) return;
    uint32_t dropped = 0;
    auto events = bleScanner.drainNotifications(dropped);
    for (const auto& ev : events) {
        JsonDocument doc;
        doc["jsonrpc"] = "2.0";
        doc["method"]  = "notifications/ble/value";
        JsonObject p = doc["params"].to<JsonObject>();
        p["handle"]    = ev.handle;
        p["uuid"]      = ev.uuid;
        p["valueHex"]  = ev.valueHex;
        p["valueText"] = mcp::blecore::hexToAscii(ev.valueHex);
        p["ts"]        = ev.timestampMs;
        p["length"]    = ev.length;
        if (ev.truncated) p["truncated"] = true;
        if (dropped) { p["dropped"] = dropped; dropped = 0; }
        std::string out; serializeJson(doc, out);
        mcpServer.sendToClient(static_cast<uint8_t>(bleNotifyOwner), out);
    }
}
#endif

// Task handles
TaskHandle_t mcpTaskHandle = nullptr;

// MCP task function — also drives the periodic UDP broadcast.
// live = the system/features method: adds counters and measurements that
// change all the time.  The polled device://features resource leaves them out
// so it is only re-published on real state changes.
static void fillFeatures(JsonObject root, bool live) {
    featureRegistry.toJson(root);
    JsonObject mp = root["memoryPlan"].to<JsonObject>();
    mp["mode"]              = mcp::mem::modeName(memoryPlan.mode);
    mp["busHistoryInPsram"] = memoryPlan.busHistoryInPsram;
    mp["busHistoryCap"]     = memoryPlan.busHistoryCap;
    mp["bleMaxDevices"]     = memoryPlan.bleMaxDevices;
    mp["bleCaptureBytes"]   = memoryPlan.bleCaptureBytes;
    mp["bleValueBytes"]     = memoryPlan.bleValueBytes;
    mp["bleValueBudget"]    = memoryPlan.bleValueBudget;

    JsonObject b = root["board"].to<JsonObject>();
    b["name"] = BOARD_NAME;
#ifdef BOARD_ESP32MCP_BOARD
    {
        const auto& caps = mcpBoard.capabilities();
        const bool termOn = mcpBoard.terminationOn();
        const bool txOn   = mcpBoard.txEnableSwitchOn();
        b["variant"]     = mcp::board::variantName(mcpBoard.variant());
        b["strapMv"]     = mcpBoard.strapMv();
        if (live) b["vin"] = std::round(mcpBoard.lastVin() * 100.0f) / 100.0f;
        b["termination"] = termOn;
        b["txEnable"]    = txOn;
        b["qwiicPower"]  = mcpBoard.qwiicPower();
        JsonObject c = b["capabilities"].to<JsonObject>();
        c["can"]        = caps.can;
        c["rs485"]      = caps.rs485;
        c["opto0183"]   = caps.opto0183;
        c["talker0183"] = caps.talker0183;
        c["ttl"]        = caps.ttl;
        c["kline"]      = caps.kline;
        c["wake"]       = caps.wake;
        c["uart1"]      = caps.uart1;
        c["uart2"]      = caps.uart2;
        c["defaultCanBitrate"] = caps.defaultCanBitrate;
        c["termination"] = mcp::board::termExpectName(caps.termination);
        const auto cs = canBus.status();
        const uint32_t ec = live ? std::max(cs.driver.txErrors, cs.driver.rxErrors) : 0;
        const auto warns = mcpBoard.warnings(termOn, txOn, ec, cs.busOff());
        if (!warns.empty()) {
            JsonArray w = b["warnings"].to<JsonArray>();
            for (const auto& s : warns) w.add(s);
        }
    }
#endif
    JsonObject buses = root["buses"].to<JsonObject>();
#if BOARD_HAS_CAN
    canBus.status().toJson(buses["can"].to<JsonObject>(), live);
#endif
    serialBus.status().toJson(buses["serial"].to<JsonObject>(), live);
    powerMgr.featuresJson(root["power"].to<JsonObject>());
}

static std::string featuresJson() {
    JsonDocument doc;
    fillFeatures(doc.to<JsonObject>(), false);
    std::string out; serializeJson(doc, out); return out;
}

// Re-publish device://features when any feature changes state, so subscribed
// clients get notifications/resources/updated (polled: BLE and OTA state
// change on their own tasks).
static void refreshFeaturesResource(bool force = false) {
    static std::string last;
    std::string now = featuresJson();
    if (!force && now == last) return;
    last = now;
    mcpServer.registerResource(mcp::MCPResource(
        "Device features", FEATURES_URI, "application/json", now));
    if (!force) mcpServer.broadcastResourceUpdate(FEATURES_URI);
}

#if MCP_TLS
// Start https://.../mcp and wss://.../ws (issue #23).  Needs the network up:
// the certificate names the device's hostname and IP address.
static void startTls(const mcp::auth::Credentials& mcpCreds) {
    {
        mcp::tls::Identity id;
        std::string err;
        const std::string host = discoveryManager.getConfig().hostname.c_str();
        const std::string ip = networkManager.getIPAddress().c_str();
        if (!mcp::tls::loadOrCreateIdentity(host, ip, false, id, err)) {
            Serial.printf("[TLS] certificate setup failed: %s; TLS disabled\n", err.c_str());
            log_e("[TLS] certificate setup failed: %s", err.c_str());
        } else {
            mcpTls.setCredentials(mcpCreds);
            if (mcpTls.begin(id.certPem, id.keyPem, 443)) {
                tlsCertPem = id.certPem;
                tlsFingerprint = id.fingerprint;
                std::string names;
                for (const auto& n : id.names) names += (names.empty() ? "" : ", ") + n;
                Serial.printf("[TLS] https://%s/mcp and wss://%s/ws on port 443\n", ip.c_str(), ip.c_str());
                Serial.printf("[TLS] certificate for %s\n", names.c_str());
                Serial.printf("[TLS] SHA-256 fingerprint: %s\n", id.fingerprint.c_str());
                log_i("[TLS] port 443 up, certificate for %s, SHA-256 %s", names.c_str(), id.fingerprint.c_str());
                bool ipCovered = false;
                for (const auto& n : id.names) ipCovered |= (n == ip);
                if (!ipCovered)
                    Serial.printf("[TLS] note: %s is not in the certificate (made for another address); "
                                  "use %s.local, or `tls rotate`\n", ip.c_str(), host.c_str());
            } else {
                Serial.println("[TLS] could not start the HTTPS server; TLS disabled");
                log_e("[TLS] could not start the HTTPS server");
            }
        }
    }
}
#endif

void mcpTask(void* parameter) {
    uint32_t lastFeatureCheck = 0;
    while (true) {
        mcpServer.handleClient();
        mcpHttp.pump();
#if MCP_TLS
        {
            static bool tlsStarted = false;
            if (!tlsStarted && networkManager.isConnected()) {
                tlsStarted = true;
                startTls(tlsCreds);
            }
            mcpTls.pump();
        }
#endif
#if BOARD_HAS_BLE
        pushBleNotifications();
#endif
        discoveryManager.update();
        if (millis() - lastFeatureCheck >= 500) {
            lastFeatureCheck = millis();
            refreshFeaturesResource();
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// Serialise a BLEServiceInfo vector into a JSON-RPC result envelope under
// "result.services".  Shared by the ble/services/start and ble/services/results
// handlers.
static std::string buildServicesResponse(uint32_t id,
                                         const std::vector<mcp::BLEServiceInfo>& services,
                                         bool connected) {
    JsonDocument doc;
    doc["jsonrpc"] = "2.0";
    doc["id"] = id;
    doc["result"]["connected"] = connected;
    JsonArray svcArr = doc["result"]["services"].to<JsonArray>();
    for (const auto& svc : services) {
        JsonObject so = svcArr.add<JsonObject>();
        so["uuid"] = svc.uuid;
        JsonArray chrArr = so["characteristics"].to<JsonArray>();
        for (const auto& chr : svc.characteristics) {
            JsonObject co = chrArr.add<JsonObject>();
            co["handle"]     = chr.handle;
            co["uuid"]       = chr.uuid;
            co["properties"] = chr.properties;
            if (!chr.valueHex.empty())  co["valueHex"] = chr.valueHex;
            if (!chr.valueText.empty()) co["valueText"] = chr.valueText;
            if (!chr.valueHex.empty())  co["length"] = chr.valueLength;
            if (chr.truncated)          co["truncated"] = true;
            if (chr.readError) {
                co["readError"] = mcp::blesec::attErrorName(chr.readError);
                if (mcp::blesec::attErrorNeedsPairing(chr.readError)) co["needsPairing"] = true;
            }
        }
    }
    std::string out; serializeJson(doc, out); return out;
}

// ---------------------------------------------------------------------------
// Buses (M0) and ESP32MCPBoard support (M1)
// ---------------------------------------------------------------------------
static std::string rpcResult(uint32_t id, const std::string& resultJson) {
    std::string out = "{\"jsonrpc\":\"2.0\",\"id\":";
    out += std::to_string(id);
    out += ",\"result\":";
    out += resultJson;
    out += "}";
    return out;
}

static std::string rpcInvalidParams(uint32_t id, const char* msg) {
    JsonDocument doc;
    doc["jsonrpc"] = "2.0";
    doc["id"] = id;
    doc["error"]["code"] = -32602;
    doc["error"]["message"] = msg;
    std::string out; serializeJson(doc, out); return out;
}

static std::string captureBusyError(uint32_t id, const char* feature) {
    mcp::features::Decision d;
    d.kind = mcp::features::Decision::Kind::Busy;
    d.feature = feature;
    d.blockedBy = feature;
    d.state = "capturing";
    d.retryAfterMs = BUS_READ_MAX_MS;
    return mcp::features::busyError(id, d);
}

// Append ,"bus":{status} to a JSON object string produced by toJson().
template <typename StatusT>
static std::string withBusStatus(std::string obj, const StatusT& st) {
    JsonDocument doc;
    st.toJson(doc.to<JsonObject>(), true);
    std::string s; serializeJson(doc, s);
    if (!obj.empty() && obj.back() == '}') {
        obj.pop_back();
        obj += ",\"bus\":";
        obj += s;
        obj += "}";
    }
    return obj;
}

#ifdef BOARD_ESP32MCP_BOARD
// Pins to a defined state before anything else touches them.  The board's
// pull-ups / pull-downs already hold these through reset; this keeps them there.
static void boardInit() {
    pinMode(BOARD_PIN_WAKE_N, INPUT);        // OBD wake comparator (push-pull); unconnected elsewhere
    pinMode(BOARD_PIN_TXEN_SENSE, INPUT);    // external pull-up, SW3 pole 2 grounds it
    pinMode(BOARD_PIN_TERM_SENSE, INPUT);    // external pull-up, SW3 pole 4 grounds it
    pinMode(BOARD_PIN_VSENSE_EN, OUTPUT);
    digitalWrite(BOARD_PIN_VSENSE_EN, LOW);  // VIN divider off (no battery drain)
    pinMode(BOARD_PIN_UART1_DE, OUTPUT);
    digitalWrite(BOARD_PIN_UART1_DE, LOW);   // RS-485/422 driver off: receive only
    pinMode(BOARD_PIN_LED_CAN, OUTPUT);
    digitalWrite(BOARD_PIN_LED_CAN, LOW);
    pinMode(BOARD_PIN_LED_SER, OUTPUT);
    digitalWrite(BOARD_PIN_LED_SER, LOW);
    // CAN_STB stays HIGH (pull-up, standby) until TwaiCanPort::start drives it LOW.

    mcpBoard.detect();   // waits until the high-impedance strap has settled
    Serial.printf("[board] ESP32MCPBoard variant=%s (ID strap %u mV)\n",
                  mcp::board::variantName(mcpBoard.variant()), (unsigned)mcpBoard.strapMv());
    if (mcpBoard.variant() == mcp::board::Variant::Unknown) {
        Serial.println("[board] unknown ID strap: safe defaults (CAN listen-only, UART1 receive only)");
    }
    const float vin = mcpBoard.sampleVin();
    if (mcpBoard.capabilities().wake) {
        // Poll-timer wake with the engine still off: back to sleep before
        // anything power-hungry starts.  Does not return in that case.
        mcp::PowerManager::timerWakeRecheck(BOARD_PIN_WAKE_N, BOARD_CAN_RX, vin,
                                            digitalRead(BOARD_PIN_WAKE_N) == LOW);
    }
    Serial.printf("[board] TX-EN %s, termination %s, VIN %.2f V\n",
                  mcpBoard.txEnableSwitchOn() ? "ON" : "off", mcpBoard.terminationOn() ? "ON" : "off",
                  vin);
    // Qwiic power on: it also feeds the I2C pull-ups, needed for the boot scan.
    mcpBoard.setQwiicPower(true);
    delay(20);
}
#endif

// Configuration persisted in NVS "buses".  CAN listen-only is never
// persisted: every boot starts listen-only.
static void startBuses() {
    Preferences prefs;
    prefs.begin(BUSES_NVS_NAMESPACE, /*readOnly=*/true);
#if BOARD_HAS_CAN
    uint32_t defaultBitrate = 250000;
#ifdef BOARD_ESP32MCP_BOARD
    defaultBitrate = mcpBoard.capabilities().defaultCanBitrate;
#endif
    // can_br: a fixed bitrate, or 0 = detect by listening (the default when nothing is stored).
    mcp::can::Config cc;
    const uint32_t stored = prefs.getUInt("can_br", 0);
    cc.autoBitrate = !mcp::can::validBitrate(stored);
    cc.bitrate = cc.autoBitrate ? defaultBitrate : stored;
    cc.listenOnly = true;
    canBus.requestConfig(cc);
#endif
    mcp::serial::Config sc;
    sc.baud = prefs.getUInt("ser_baud", 4800);
    if (!mcp::serial::validBaud(sc.baud)) sc.baud = 4800;
    sc.invertRx = prefs.getBool("ser_inv_rx", false);
    sc.invertTx = prefs.getBool("ser_inv_tx", false);
    prefs.end();
    serialBus.requestConfig(sc);

#if BOARD_HAS_CAN
    canBus.setSink([](const mcp::CANFrame& f) { mcp::can::pushToHistory(BUS_HISTORY, f); });
#ifdef BOARD_ESP32MCP_BOARD
    // While TX-EN (SW3 pole 2) reads open the controller is held listen-only.
    canBus.setTxGate([] { return mcpBoard.txEnableSwitchOn(); });
#endif
    xTaskCreatePinnedToCore([](void*) {
        for (;;) canBus.service(100);
    }, "CANTask", 4096, nullptr, 2, nullptr, 1);
#endif
    serialBus.setSink([](const std::string& line) { BUS_HISTORY.pushNMEA(line); });
#ifdef BOARD_ESP32MCP_BOARD
    serialBus.setAvailable(mcpBoard.capabilities().uart1);
    // Lab RS-485: receiver always on, so a half-duplex transmit echoes back.
    uart1Port.setDropEcho(mcpBoard.capabilities().rs485);
#endif
    xTaskCreatePinnedToCore([](void*) {
        for (;;) {
            serialBus.service();
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }, "SerialBusTask", 4096, nullptr, 1, nullptr, 1);
}

static void registerBusHandlers() {
#if BOARD_HAS_CAN
    // buses/can/read — live frames for durationMs (max 5 s), raw or parsed.
    mcpServer.registerMethodHandler("buses/can/read",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            uint32_t dur = p["durationMs"] | 1000u;
            if (dur > BUS_READ_MAX_MS) dur = BUS_READ_MAX_MS;
            const std::string mode = p["mode"] | "parsed";
            if (mode != "parsed" && mode != "raw") return rpcInvalidParams(id, "mode must be parsed or raw");
            const uint32_t maxFrames = p["maxFrames"] | 200u;
            const auto cst = canBus.status();
            if (!cst.running) {
                return mcp::features::notReadyError(id, "bus.can", "CAN controller is not running",
                                                    "buses/can/config");
            }
            if (cst.detect == mcp::can::Detect::Probing) {
                mcp::features::Decision d;
                d.kind = mcp::features::Decision::Kind::Busy;
                d.feature = "bus.can.read";
                d.blockedBy = "bus.can";
                d.state = "detectingBitrate";
                d.retryAfterMs = cst.probeTotalLeftMs;
                return mcp::features::busyError(id, d);
            }
            if (cst.detect == mcp::can::Detect::Failed) {
                return mcp::features::notReadyError(id, "bus.can",
                    "CAN bitrate not detected: no valid traffic at 250, 500 or 1000 kbit/s. The bus may be "
                    "idle (ignition off, or a gateway that answers only requests). Set the rate with "
                    "buses/can/config {\"bitrate\": 500000}", "buses/can/config");
            }
            if (!canBus.beginCapture(maxFrames)) return captureBusyError(id, "bus.can.read");
            vTaskDelay(pdMS_TO_TICKS(dur));
            const auto frames = canBus.endCapture();
            const auto pm = mode == "raw" ? mcp::ParseMode::RAW : mcp::ParseMode::PARSED;
            return rpcResult(id, withBusStatus(mcp::can::framesToResult(frames, pm, dur).toJson(pm),
                                               canBus.status()));
        });

    // buses/can/config — bitrate (persisted) and listen-only (never persisted).
    mcpServer.registerMethodHandler("buses/can/config",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            mcp::can::Config cfg = canBus.config();
            if (p["bitrate"].is<const char*>()) {
                if (std::string(p["bitrate"].as<const char*>()) != "auto") {
                    return rpcInvalidParams(id, "bitrate must be \"auto\", 125000, 250000, 500000 or 1000000");
                }
                cfg.autoBitrate = true;
            } else if (!p["bitrate"].isNull()) {
                cfg.autoBitrate = false;
                cfg.bitrate = p["bitrate"].as<uint32_t>();
            }
            if (!p["listenOnly"].isNull()) cfg.listenOnly = p["listenOnly"].as<bool>();
            if (!canBus.requestConfig(cfg)) {
                return rpcInvalidParams(id, "bitrate must be \"auto\", 125000, 250000, 500000 or 1000000");
            }
            Preferences prefs;
            prefs.begin(BUSES_NVS_NAMESPACE, false);
            prefs.putUInt("can_br", cfg.autoBitrate ? 0u : cfg.bitrate);
            prefs.end();
            vTaskDelay(pdMS_TO_TICKS(250));   // let the CAN task apply it
            JsonDocument doc;
            canBus.status().toJson(doc.to<JsonObject>(), true);
            std::string s; serializeJson(doc, s);
            return rpcResult(id, s);
        });

    // buses/can/send — one frame.  Structured errors: txDisabledByHardware,
    // listenOnly, busOff, notRunning, txFailed (see README).
    mcpServer.registerMethodHandler("buses/can/send",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            if (!p["id"].is<uint32_t>()) return rpcInvalidParams(id, "id (integer) is required");
            mcp::CANFrameRaw f{};
            f.id = p["id"].as<uint32_t>();
            f.extended = p["extended"].isNull() ? f.id > 0x7FF : p["extended"].as<bool>();
            f.rtr = p["rtr"] | false;
            uint8_t len = 0;
            const char* hex = p["data"] | "";
            if (!mcp::can::parseHexPayload(hex, f.data, len)) {
                return rpcInvalidParams(id, "data must be up to 8 bytes of hex");
            }
            f.dlc = len;
            const auto err = canBus.send(f);
            if (err != mcp::can::SendError::None) {
                return mcp::can::sendErrorJson(id, err, canBus.status().nextRecoveryMs);
            }
            return rpcResult(id, "{\"sent\":true}");
        });
#else
    mcpServer.registerUnavailableNamespace("buses/can/", "bus.can", "no CAN controller on this board");
#endif

    // buses/serial/read — live lines from UART1 for durationMs (max 5 s).
    mcpServer.registerMethodHandler("buses/serial/read",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            uint32_t dur = p["durationMs"] | 1000u;
            if (dur > BUS_READ_MAX_MS) dur = BUS_READ_MAX_MS;
            const std::string mode = p["mode"] | "parsed";
            if (mode != "parsed" && mode != "raw") return rpcInvalidParams(id, "mode must be parsed or raw");
            const uint32_t maxLines = p["maxLines"] | 100u;
            if (!serialBus.status().available) {
                return mcp::features::unavailableError(id, "bus.serial",
                                                       "UART1 is not connected on this board variant");
            }
            if (!serialBus.beginCapture(maxLines)) return captureBusyError(id, "bus.serial.read");
            vTaskDelay(pdMS_TO_TICKS(dur));
            const auto lines = serialBus.endCapture();
            const auto pm = mode == "raw" ? mcp::ParseMode::RAW : mcp::ParseMode::PARSED;
            return rpcResult(id, withBusStatus(mcp::serial::linesToResult(lines, pm, dur).toJson(pm),
                                               serialBus.status()));
        });

    // buses/serial/config — baud and RX / TX inversion (persisted).
    mcpServer.registerMethodHandler("buses/serial/config",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            mcp::serial::Config cfg = serialBus.config();
            if (!p["baud"].isNull()) cfg.baud = p["baud"].as<uint32_t>();
            if (!p["invertRx"].isNull()) cfg.invertRx = p["invertRx"].as<bool>();
            if (!p["invertTx"].isNull()) cfg.invertTx = p["invertTx"].as<bool>();
            if (!serialBus.requestConfig(cfg)) return rpcInvalidParams(id, "baud must be 1200..921600");
            Preferences prefs;
            prefs.begin(BUSES_NVS_NAMESPACE, false);
            prefs.putUInt("ser_baud", cfg.baud);
            prefs.putBool("ser_inv_rx", cfg.invertRx);
            prefs.putBool("ser_inv_tx", cfg.invertTx);
            prefs.end();
            vTaskDelay(pdMS_TO_TICKS(50));
            JsonDocument doc;
            serialBus.status().toJson(doc.to<JsonObject>(), true);
            std::string s; serializeJson(doc, s);
            return rpcResult(id, s);
        });

#ifdef BOARD_ESP32MCP_BOARD
    // qwiic/power — on, off or cycle the switched Qwiic 3V3 rail (which also
    // feeds the I2C pull-ups).  Sensors need sensors/i2c/scan afterwards.
    mcpServer.registerMethodHandler("qwiic/power",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            const std::string action = p["action"] | "cycle";
            uint32_t offMs = p["offMs"] | 200u;
            if (offMs < 10) offMs = 10;
            if (offMs > 5000) offMs = 5000;
            if (action != "on" && action != "off" && action != "cycle") {
                return rpcInvalidParams(id, "action must be on, off or cycle");
            }
            JsonDocument doc;
            JsonObject r = doc.to<JsonObject>();
            if (action == "off" || action == "cycle") {
                i2cBus.releaseLines();
                mcpBoard.setQwiicPower(false);
            }
            if (action == "cycle") delay(offMs);
            if (action == "on" || action == "cycle") {
                mcpBoard.setQwiicPower(true);
                delay(20);
                const auto rec = i2cBus.recoverBus();
                JsonObject ro = r["recovery"].to<JsonObject>();
                ro["sdaStuckBefore"] = rec.sdaStuckBefore;
                ro["sclStuck"] = rec.sclStuck;
                ro["busFree"] = rec.busFree;
                r["next"] = "sensors/i2c/scan";
            }
            r["qwiicPower"] = mcpBoard.qwiicPower();
            std::string s; serializeJson(doc, s);
            return rpcResult(id, s);
        });
#else
    mcpServer.registerUnavailableNamespace("qwiic/", "qwiic.power",
                                           "no switched Qwiic power on this board");
#endif
}

// ---------------------------------------------------------------------------
// Power management (PowerManager / PowerPolicy)
// ---------------------------------------------------------------------------
static void powerBegin() {
    mcp::PowerManager::Hooks h;
    bool comparator = false;
    int wakePin = -1, canRxPin = -1;
#ifdef BOARD_ESP32MCP_BOARD
    h.vin = [](float& v) { v = mcpBoard.lastVin(); return true; };   // sampled at boot, then every 5 s
    comparator = mcpBoard.capabilities().wake;
    if (comparator) {
        wakePin = BOARD_PIN_WAKE_N;
        canRxPin = BOARD_CAN_RX;
        h.wakePinLow = [] { return digitalRead(BOARD_PIN_WAKE_N) == LOW; };
    }
#endif
#if BOARD_HAS_CAN
    h.lastCanRxMs = [] { return canBus.lastRxMs(); };
#endif
    h.lastClientMs  = [] { return mcpServer.lastMessageMs(); };
    h.serialRunning = [] { return serialBus.status().running; };
    h.beforeSleep = [] {
#if BOARD_HAS_CAN
        const auto cs = canBus.status();
        if (cs.detect == mcp::can::Detect::Detected) powerMgr.setCanBitrateHint(cs.activeBitrate);
#endif
#ifdef BOARD_ESP32MCP_BOARD
        rgbLedWrite(BOARD_LED_PIN, 0, 0, 0);   // a WS2812 keeps its last colour while powered
        digitalWrite(BOARD_PIN_LED_CAN, LOW);
        digitalWrite(BOARD_PIN_LED_SER, LOW);
        mcpBoard.setQwiicPower(false);
#endif
    };
    powerMgr.begin(comparator, wakePin, canRxPin, h);
#if BOARD_HAS_CAN
    if (powerMgr.canBitrateHint()) canBus.setProbeFirst(powerMgr.canBitrateHint());
#endif
}

static void registerPowerHandlers() {
    // power/status — runtime mode, CPU frequency, light-sleep blockers, VIN,
    // deep-sleep state and timers, wake cause.
    mcpServer.registerMethodHandler("power/status",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            JsonDocument doc;
            powerMgr.statusJson(doc.to<JsonObject>());
            std::string s; serializeJson(doc, s);
            return rpcResult(id, s);
        });

    // power/config — persisted; returns the new status.
    mcpServer.registerMethodHandler("power/config",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            mcp::power::Config c = powerMgr.config();
            if (!p["mode"].isNull() && !mcp::power::parseMode(p["mode"] | "", c.mode)) {
                return rpcInvalidParams(id, "mode must be performance, balanced or low");
            }
            if (!p["sleep"].isNull()) {
                const std::string s = p["sleep"] | "";
                if (s != "auto" && s != "never") return rpcInvalidParams(id, "sleep must be auto or never");
                c.sleep = s == "auto" ? mcp::power::SleepPolicy::Auto : mcp::power::SleepPolicy::Never;
            }
            if (!p["chargingVin"].isNull())       c.chargingVin       = p["chargingVin"].as<float>();
            if (!p["lowBatteryVin"].isNull())     c.lowBatteryVin     = p["lowBatteryVin"].as<float>();
            if (!p["idleBeforeSleepMs"].isNull()) c.idleBeforeSleepMs = p["idleBeforeSleepMs"].as<uint32_t>();
            if (!p["wakeGraceMs"].isNull())       c.wakeGraceMs       = p["wakeGraceMs"].as<uint32_t>();
            if (!p["canQuietMs"].isNull())        c.canQuietMs        = p["canQuietMs"].as<uint32_t>();
            if (!p["clientQuietMs"].isNull())     c.clientQuietMs     = p["clientQuietMs"].as<uint32_t>();
            if (!p["lowBatteryHoldMs"].isNull())  c.lowBatteryHoldMs  = p["lowBatteryHoldMs"].as<uint32_t>();
            if (!p["pollMs"].isNull())            c.pollMs            = p["pollMs"].as<uint32_t>();
            if (!p["maxQuietCanWakes"].isNull())  c.maxQuietCanWakes  = p["maxQuietCanWakes"].as<uint8_t>();
            powerMgr.setConfig(c);   // clamped to safe ranges
            JsonDocument doc;
            powerMgr.statusJson(doc.to<JsonObject>());
            std::string s; serializeJson(doc, s);
            return rpcResult(id, s);
        });
}

void setup() {
    Serial.begin(115200);
    Serial.println("Starting up...");
#ifdef BOARD_ESP32MCP_BOARD
    boardInit();
#endif
#if MCP_TLS
    // TLS sessions need ~40 KB of buffers each: keep them out of the
    // internal heap (issue #23).  Before anything uses mbedTLS.
    if (psramFound()) mcp::tls::useSpiramForMbedtls();
#endif

    // Initialise the BLE stack FIRST, while the heap is still unfragmented.
    // Bluetooth needs large contiguous allocations (bt_workqueue, controller
    // RAM); doing this after the bus-history ring buffers allocate fails with
    // "BTU_StartUp Unable to allocate resources for bt_workqueue".
#if BOARD_HAS_BLE
    bleScanner.begin();
#endif

    // Decide how bus history and BLE capture share memory, based on what this
    // board actually has (PSRAM detected at runtime).  Must run before
    // BUS_HISTORY.begin() allocates its ring buffers.
    {
        const mcp::mem::MemoryPlan plan = mcp::mem::planMemory(
            psramFound(), static_cast<uint32_t>(ESP.getFreePsram()),
            BOARD_HAS_BLE != 0, BOARD_BUS_HISTORY_HEAP_CAP);
        memoryPlan = plan;
        mcp::BusHistory::setMemoryPolicy(plan.busHistoryInPsram, plan.busHistoryCap);
#if BOARD_HAS_BLE
        bleScanner.setCaptureLimits(plan.bleMaxDevices, plan.bleCaptureBytes, plan.bleValueBytes,
                                    plan.bleValueBudget);
#endif
        Serial.printf("[mem] plan=%s psram=%u busHistoryCap=%u bleDevices=%u bleBytes=%u\n",
                      mcp::mem::modeName(plan.mode), (unsigned)ESP.getFreePsram(),
                      (unsigned)plan.busHistoryCap, (unsigned)plan.bleMaxDevices,
                      (unsigned)plan.bleCaptureBytes);
    }

    // Initialize LittleFS
    if (!LittleFS.begin(true)) {
        Serial.println("LittleFS Mount Failed");
        return;
    }

    // Initialise bus history ring buffers (loads config from LittleFS; allocates
    // from free heap if no explicit sizes are configured).
    BUS_HISTORY.begin();
    // Wire the announce callback so that a config change re-advertises
    // capabilities to LAN clients immediately.
    BUS_HISTORY.setAnnounceCb([&]() { discoveryManager.announceCapabilityChange(); });
    // Give McpNetworkManager access for the /bus-history HTTP endpoints.
    networkManager.setBusHistory(&BUS_HISTORY);
    // Give DiscoveryManager a way to embed history info in capability beacons.
    discoveryManager.setHistoryInfoCb([]() -> std::string {
        return BUS_HISTORY.configToJson();
    });

    // Register bus/history/* MCP handlers.
    mcpServer.registerMethodHandler("bus/history/read",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            std::string type = "can";
            if (p["type"].is<const char*>()) type = p["type"].as<const char*>();
            uint32_t limit = p["limit"] | 0u;

            if (type == "can")      return BUS_HISTORY.canSnapshotJson(id, limit);
            if (type == "nmea")     return BUS_HISTORY.nmeaSnapshotJson(id, limit);
            if (type == "nmea2000") return BUS_HISTORY.nmea2000SnapshotJson(id, limit);
            if (type == "obdii")    return BUS_HISTORY.obdiiSnapshotJson(id, limit);

            // Unknown type — return an error.
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"]      = id;
            doc["error"]["code"]    = -32602;
            doc["error"]["message"] = "Unknown history type; use can|nmea|nmea2000|obdii";
            std::string out; serializeJson(doc, out); return out;
        });

    mcpServer.registerMethodHandler("bus/history/config/get",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            std::string cfg = BUS_HISTORY.configToJson();
            // Wrap in a JSON-RPC result envelope.
            std::string out = "{\"jsonrpc\":\"2.0\",\"id\":";
            char tmp[16]; std::snprintf(tmp, sizeof(tmp), "%u", (unsigned)id);
            out += tmp; out += ",\"result\":"; out += cfg; out += "}";
            return out;
        });

    mcpServer.registerMethodHandler("bus/history/config/set",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            mcp::BusHistoryConfig cfg = BUS_HISTORY.getConfig();
            auto applyUint = [&](const char* key, uint32_t& field) {
                if (p[key].is<unsigned int>() || p[key].is<int>())
                    field = p[key].as<uint32_t>();
            };
            applyUint("canFrameCount",     cfg.canFrameCount);
            applyUint("nmeaLineCount",     cfg.nmeaLineCount);
            applyUint("nmea2000Count",     cfg.nmea2000Count);
            applyUint("obdiiCount",        cfg.obdiiCount);
            applyUint("ramBudgetBytes",    cfg.ramBudgetBytes);
            applyUint("safetyMarginBytes", cfg.safetyMarginBytes);
            BUS_HISTORY.setConfig(cfg); // persists + reallocates + announces

            std::string cfgJson = BUS_HISTORY.configToJson();
            std::string out = "{\"jsonrpc\":\"2.0\",\"id\":";
            char tmp[16]; std::snprintf(tmp, sizeof(tmp), "%u", (unsigned)id);
            out += tmp; out += ",\"result\":"; out += cfgJson; out += "}";
            return out;
        });

    // Power management before the buses: it reads the wake cause and gives the
    // CAN bitrate detection the rate it found before a deep sleep.
    powerBegin();
    // Bus tasks feed the history ring buffers allocated above.
    startBuses();
    registerBusHandlers();
    registerPowerHandlers();

    // Initialize OTA manager — loads password from NVS, registers /ota/* routes.
    otaManager.begin();
#if BOARD_HAS_BLE
    // OTA wins over BLE: an authenticated upload stops the scan and drops the
    // GATT link (both only record intent under the scanner's mutex; the GATT
    // task does the controller work), and BLE stays blocked until it ends.
    otaManager.setUpdateStartHook([] {
        bleScanner.stopScan();
        bleScanner.disconnect();
    });
#endif
    networkManager.setOTAManager(&otaManager);

    // Initialize discovery manager (loads NVS config; hostname derived from MAC
    // if not previously set).  Must be called before networkManager.begin() so
    // the mDNS/broadcast callbacks fire correctly when the network comes up.
    DiscoveryConfig discoveryCfg;
    discoveryCfg.mcpPort  = BOARD_MCP_PORT;
    discoveryCfg.httpPort = BOARD_HTTP_PORT;
    discoveryManager.begin(discoveryCfg);
    networkManager.setDiscoveryManager(&discoveryManager);

    // MCP credentials are loaded before the network starts so both transports
    // (WebSocket :9000 and Streamable HTTP /mcp) are authenticated from the
    // first request.
    const mcp::auth::Credentials mcpCreds = loadMcpCredentials();
#if MCP_TLS
    tlsCreds = mcpCreds;
#endif
    mcpHttp.setCredentials(mcpCreds);
    networkManager.setCredentials(mcpCreds);   // port-80 endpoints (#22)
    // An HTTP session that owns a BLE scan, link or subscription is never
    // evicted to make room for another session (it would drop the link).
    mcpHttp.setPinnedCheck([](uint8_t cid) {
#if BOARD_HAS_BLE
        return featureRegistry.owner("ble.central.gatt") == cid ||
               featureRegistry.owner("ble.central.scan") == cid ||
               bleNotifyOwner == cid;
#else
        (void)cid;
        return false;
#endif
    });
    networkManager.setRouteRegistrar([](AsyncWebServer& web) {
        mcpHttp.registerRoutes(web);
#if MCP_TLS
        // The device's self-signed certificate, for clients to trust or pin.
        // Public data; check the fingerprint against `tls show` on serial.
        web.on("/tls.pem", HTTP_GET, [](AsyncWebServerRequest* req) {
            if (tlsCertPem.empty()) { req->send(404, "text/plain", "TLS not running"); return; }
            req->send(200, "application/x-pem-file", tlsCertPem.c_str());
        });
#endif
    });

    // Start network manager
    networkManager.begin();

    // Wait for network connection or AP mode
    while (!networkManager.isConnected() && networkManager.getIPAddress().isEmpty()) {
        delay(100);
    }

    Serial.print("Device IP: ");
    Serial.println(networkManager.getIPAddress());

    // Initialize MCP server — authenticated unless this is a lab build with
    // no token provisioned (see loadMcpCredentials()).
    mcpServer.setCredentials(mcpCreds);
    mcpServer.setMaxClients(MCP_MAX_CLIENTS);
    mcpServer.setRateLimit(MCP_RATE_BURST, MCP_RATE_PER_SEC);
    mcpServer.begin(networkManager.isConnected());
#if MCP_TLS
    // TLS starts from the MCP task once WiFi is connected (startTls()).
#endif
    // Immediately announce MCP capability so LAN listeners learn the server
    // is ready (sensor list is still empty at this point; will be updated
    // after the I2C scan below).
    discoveryManager.announceCapabilityChange();

    // Initialize I2C and scan for sensors
    i2cBus.begin(BOARD_I2C_SDA, BOARD_I2C_SCL, BOARD_I2C_FREQ);
    i2cBus.recoverBus();
    sensorManager = new SensorManager(i2cBus);
    auto devices = sensorManager->scanBus();
    Serial.printf("Found %d I2C device(s)\n", (int)devices.size());
    int initialised = sensorManager->initDrivers();
    Serial.printf("Initialised %d sensor driver(s)\n", initialised);

    // Advertise detected sensors; triggers an immediate capability re-announcement
    // so the broadcast payload and mDNS TXT records include the sensor manifest.
    discoveryManager.setSensors(makeDiscoverySensors(devices));

    // Register sensor MCP method handlers
    mcpServer.registerMethodHandler("sensors/i2c/scan",
        [](uint8_t /*cid*/, uint32_t id, const JsonObject& /*p*/) -> std::string {
#ifdef BOARD_ESP32MCP_BOARD
            if (!mcpBoard.qwiicPower()) {
                return mcp::features::notReadyError(id, "sensors.i2c",
                    "Qwiic power is off (it also powers the I2C pull-ups)", "qwiic/power");
            }
#endif
            i2cBus.recoverBus();   // a slave stuck mid-byte would hide every device
            auto response = sensorManager->buildScanResponse(id);
            // Re-advertise sensors whenever a client triggers a bus scan so the
            // discovery broadcast reflects any newly attached devices.
            discoveryManager.setSensors(makeDiscoverySensors(sensorManager->getDevices()));
            return response;
        });

    mcpServer.registerMethodHandler("sensors/read",
        [](uint8_t /*cid*/, uint32_t id, const JsonObject& p) {
            std::string sid;
            if (p["sensorId"].is<const char*>()) {
                sid = p["sensorId"].as<const char*>();
            }
            return sensorManager->buildReadResponse(id, sid);
        });

    // --- metrics/list ---
    mcpServer.registerMethodHandler("metrics/list",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            String category;
            if (p["category"].is<const char*>()) category = p["category"].as<const char*>();
            auto all = METRICS.getMetrics(category);
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            JsonArray list = doc["result"]["metrics"].to<JsonArray>();
            for (auto& [name, info] : all) {
                JsonObject m = list.add<JsonObject>();
                m["name"]        = info.name;
                m["type"]        = info.type == mcp::MetricsSystem::MetricType::COUNTER   ? "counter"
                                 : info.type == mcp::MetricsSystem::MetricType::GAUGE     ? "gauge"
                                                                                           : "histogram";
                m["description"] = info.description;
                m["unit"]        = info.unit;
                m["category"]    = info.category;
            }
            std::string out; serializeJson(doc, out); return out;
        });

    // --- metrics/get ---
    mcpServer.registerMethodHandler("metrics/get",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            String name;
            if (p["name"].is<const char*>()) name = p["name"].as<const char*>();
            auto all = METRICS.getMetrics();
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            auto it = all.find(name);
            if (it == all.end()) {
                doc["error"]["code"]    = -32602;
                doc["error"]["message"] = "Metric not found";
            } else {
                auto& info     = it->second;
                MetricValue val = METRICS.getMetric(name);
                JsonObject result = doc["result"].to<JsonObject>();
                result["name"]      = name;
                result["unit"]      = info.unit;
                result["category"]  = info.category;
                result["timestamp"] = (uint64_t)val.timestamp;
                if (info.type == mcp::MetricsSystem::MetricType::COUNTER) {
                    result["type"]  = "counter";
                    result["value"] = (int64_t)val.counter;
                } else if (info.type == mcp::MetricsSystem::MetricType::GAUGE) {
                    result["type"]  = "gauge";
                    result["value"] = val.gauge;
                } else {
                    result["type"]              = "histogram";
                    result["value"]["mean"]     = val.histogram.value;
                    result["value"]["min"]      = val.histogram.min;
                    result["value"]["max"]      = val.histogram.max;
                    result["value"]["count"]    = val.histogram.count;
                }
            }
            std::string out; serializeJson(doc, out); return out;
        });

    // --- metrics/history ---
    mcpServer.registerMethodHandler("metrics/history",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            String name;
            uint32_t seconds = 300; // 5-minute default window
            if (p["name"].is<const char*>()) name    = p["name"].as<const char*>();
            if (p["seconds"].is<int>())      seconds = p["seconds"].as<int>();
            auto history = METRICS.getMetricHistory(name, seconds);
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            JsonObject result  = doc["result"].to<JsonObject>();
            result["name"]     = name;
            JsonArray  entries = result["entries"].to<JsonArray>();
            for (auto& v : history) {
                JsonObject e = entries.add<JsonObject>();
                e["ts"]  = (uint64_t)v.timestamp;
                e["val"] = v.gauge; // union first field covers gauge, counter, histogram.value
            }
            std::string out; serializeJson(doc, out); return out;
        });

    // --- logs/query ---
    mcpServer.registerMethodHandler("logs/query",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            String name;
            uint32_t seconds = 3600; // 1-hour default window
            if (p["name"].is<const char*>()) name    = p["name"].as<const char*>();
            if (p["seconds"].is<int>())      seconds = p["seconds"].as<int>();
            auto history = METRICS.getMetricHistory(name, seconds);
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            JsonObject result = doc["result"].to<JsonObject>();
            result["name"]    = name;
            result["count"]   = (uint32_t)history.size();
            JsonArray entries = result["entries"].to<JsonArray>();
            for (auto& v : history) {
                JsonObject e = entries.add<JsonObject>();
                e["ts"]  = (uint64_t)v.timestamp;
                e["val"] = v.gauge;
            }
            std::string out; serializeJson(doc, out); return out;
        });

    // --- logs/clear ---
    mcpServer.registerMethodHandler("logs/clear",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            METRICS.clearHistory();
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["ok"] = true;
            std::string out; serializeJson(doc, out); return out;
        });

    // --- Feature / state model (issue #15) ---
    // Every feature that can be blocked, compiled out or owned by a client is
    // declared here; handlers ask featureRegistry.checkStart() before starting
    // work and answer refusals with structured errors (-32010..-32013).
    {
        using namespace mcp::features;
        Feature ota;
        ota.id = "ota";
        ota.conflictsWith = {"ble.central.scan", "ble.central.gatt", "ble.peripheral"};
        ota.status = []() {
            Status st;
            st.active = otaManager.isUpdating();
            if (st.active) st.detail = "flashing";
            return st;
        };
        featureRegistry.add(ota);

        Feature scan;
        scan.id = "ble.central.scan";
        scan.resolve = "ble/scan/stop";
#if BOARD_HAS_BLE
        scan.status = []() {
            Status st;
            st.active = bleScanner.isScanning();
            if (!st.active) return st;
            st.detail = "scanning";
            uint32_t dur = bleScanner.getScanDurationMs();
            uint64_t startAt = bleScanner.getScanStartedAt();
            if (dur != 0 && startAt != 0) {
                uint64_t elapsed = millis() - startAt;
                st.retryAfterMs = elapsed >= dur ? 0u : (uint32_t)(dur - elapsed);
            }
            return st;
        };
        scan.release = []() { bleScanner.stopScan(); };
#else
        scan.available = false;
        scan.unavailableReason = BLE_UNAVAILABLE_REASON;
#endif
        featureRegistry.add(scan);

        Feature gatt;
        gatt.id = "ble.central.gatt";
        gatt.resolve = "ble/disconnect";
#if BOARD_HAS_BLE
        gatt.status = []() {
            Status st;
            auto gs = bleScanner.getGattState();
            st.active = gs != mcp::gattcore::GattState::Idle;
            if (st.active) st.detail = mcp::gattcore::gattStateName(gs);
            return st;
        };
        gatt.release = []() { bleScanner.disconnect(); };
#else
        gatt.available = false;
        gatt.unavailableReason = BLE_UNAVAILABLE_REASON;
#endif
        featureRegistry.add(gatt);

        // Declared so clients can see the planned policy; exclusive with the
        // central role until a time-sliced design is measured (see #15).
        Feature periph;
        periph.id = "ble.peripheral";
        periph.available = false;
        periph.unavailableReason = "not implemented";
        periph.conflictsWith = {"ble.central.scan", "ble.central.gatt"};
        featureRegistry.add(periph);

        Feature i2c;
        i2c.id = "sensors.i2c";
        featureRegistry.add(i2c);

        Feature can;
        can.id = "bus.can";
        can.resolve = "buses/can/config";
#if !BOARD_HAS_CAN
        can.available = false;
        can.unavailableReason = "no CAN controller on this board";
#else
        can.status = []() {
            Status st;
            const auto cs = canBus.status();
            st.active = cs.running;
            if (cs.running) {
                if (cs.detect == mcp::can::Detect::Probing) {
                    st.detail = "detecting bitrate (trying " + std::to_string(cs.probeBitrate / 1000) + " kbit/s)";
                } else if (cs.detect == mcp::can::Detect::Failed) {
                    st.detail = "bitrate not detected; set it with buses/can/config";
                } else {
                    st.detail = std::string(mcp::can::modeName(cs.mode)) + " " +
                                std::to_string(cs.activeBitrate / 1000) + " kbit/s" +
                                (cs.detect == mcp::can::Detect::Detected ? " (detected), " : ", ") +
                                cs.errorState();
                }
            }
            return st;
        };
#endif
        featureRegistry.add(can);

        Feature ser;
        ser.id = "bus.serial";
        ser.resolve = "buses/serial/config";
#ifdef BOARD_ESP32MCP_BOARD
        if (!mcpBoard.capabilities().uart1) {
            ser.available = false;
            ser.unavailableReason = "UART1 is not connected on this board variant";
        }
#endif
        ser.status = []() {
            Status st;
            const auto ss = serialBus.status();
            st.active = ss.running;
            if (ss.running) st.detail = std::to_string(ss.config.baud) + " baud";
            return st;
        };
        featureRegistry.add(ser);
    }

    // A disconnecting client releases what it started (stops its scan, drops
    // its GATT link) so a vanished client cannot hold the radio.
    mcpServer.setClientRemovedHook([](uint8_t cid) {
        auto released = featureRegistry.releaseClient(cid);
        for (const auto& f : released) {
            Serial.printf("[features] client#%u disconnected: released %s\n",
                          (unsigned)cid, f.c_str());
        }
    });

    // system/features — availability, state, owner and conflicts of every
    // feature, plus the active memory plan.  Also published as the
    // device://features resource (subscribe for change notifications).
    mcpServer.registerMethodHandler("system/features",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            fillFeatures(doc["result"].to<JsonObject>(), true);
            std::string out; serializeJson(doc, out); return out;
        });
    refreshFeaturesResource(true);

#if !BOARD_HAS_BLE
    mcpServer.registerUnavailableNamespace("ble/", "ble.central", BLE_UNAVAILABLE_REASON);
#endif

    // --- BLE scanning / GATT enumeration ---
    // (BLE stack initialised at the top of setup() so it allocates before the
    // bus-history ring buffers fragment the heap.)
#if BOARD_HAS_BLE

    // ble/scan — one-shot scan for `durationMs` (default 5000); 0 = continuous
    // until ble/scan/stop.  When a scan is already running the call reports
    // started:false with the remaining time so clients can tell the two apart.
    mcpServer.registerMethodHandler("ble/scan",
        [](uint8_t cid, uint32_t id, const JsonObject& p) -> std::string {
            // Already scanning, or blocked by OTA: structured -32010 naming
            // the blocker, its remaining time and how to clear it.
            auto decision = featureRegistry.checkStart("ble.central.scan");
            if (!decision.ok()) return mcp::features::decisionError(id, decision);
            uint32_t durationMs = p["durationMs"] | 5000u;
            // Optional capture filter: decides which devices are STORED (the
            // ble/scan/results filters only shape the response).
            mcp::blecore::CaptureFilter filter;
            if (p["minRssi"].is<int>()) filter.minRssi = p["minRssi"].as<int>();
            if (p["manufacturerId"].is<const char*>())
                filter.manufacturerPrefix =
                    mcp::blecore::toLowerCopy(p["manufacturerId"].as<const char*>());
            if (p["serviceUuid"].is<const char*>())
                filter.serviceUuid = mcp::blecore::toLowerCopy(p["serviceUuid"].as<const char*>());
            if (p["macPrefix"].is<const char*>())
                filter.macPrefix = mcp::blecore::toLowerCopy(p["macPrefix"].as<const char*>());
            if (!bleScanner.startScan(durationMs, filter)) {
                // Lost a race with another start: report the live blocker.
                decision = featureRegistry.checkStart("ble.central.scan");
                if (!decision.ok()) return mcp::features::decisionError(id, decision);
                return mcp::features::notReadyError(id, "ble.central.scan",
                                                    "scanner failed to start", "");
            }
            featureRegistry.setOwner("ble.central.scan", cid);
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["started"] = true;
            doc["result"]["scanning"] = bleScanner.isScanning();
            if (filter.active()) {
                JsonObject cap = doc["result"]["capture"].to<JsonObject>();
                if (filter.minRssi > -128) cap["minRssi"] = filter.minRssi;
                if (!filter.manufacturerPrefix.empty()) cap["manufacturerId"] = filter.manufacturerPrefix;
                if (!filter.serviceUuid.empty()) cap["serviceUuid"] = filter.serviceUuid;
                if (!filter.macPrefix.empty()) cap["macPrefix"] = filter.macPrefix;
            }
            std::string out; serializeJson(doc, out); return out;
        });

    // ble/scan/results — stop scan (if running) and return captured reports.
    // Optional "mac" param: case-insensitive filter that returns ONLY that
    // device with its FULL payload history.  Without mac, every device is
    // returned with only the newest MAX_PAYLOADS_VIEW payloads (count still
    // reports the true distinct total) so the response stays small even
    // under a flooded radio; the deep history is available via ?mac=.
    // Optional AND-combined response filters: serviceUuid (128-bit string),
    // manufacturerId (hex, e.g. "ffae" or "ae8f"), macPrefix (first 3 octets
    // of the MAC).  Filters only affect serialisation, never capture, so a
    // wrong filter cannot lose data.
    mcpServer.registerMethodHandler("ble/scan/results",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            bleScanner.stopScan();
            auto reports = bleScanner.getResults();
            std::string macFilter;
            if (p["mac"].is<const char*>()) {
                macFilter = p["mac"].as<const char*>();
                for (char& c : macFilter) c = static_cast<char>(tolower(c));
            }
            std::string svcFilter, mfrFilter, prefixFilter;
            if (p["serviceUuid"].is<const char*>()) svcFilter = p["serviceUuid"].as<const char*>();
            if (p["manufacturerId"].is<const char*>()) mfrFilter = p["manufacturerId"].as<const char*>();
            if (p["macPrefix"].is<const char*>()) prefixFilter = p["macPrefix"].as<const char*>();
            for (char& c : mfrFilter) c = static_cast<char>(tolower(c));
            for (char& c : prefixFilter) c = static_cast<char>(tolower(c));
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            uint64_t startAt = bleScanner.getScanStartedAt();
            uint32_t dur = bleScanner.getScanDurationMs();
            if (startAt != 0) doc["result"]["scanStartedMs"] = millis() - startAt;
            if (dur != 0 || startAt != 0) doc["result"]["durationMs"] = dur;
            doc["result"]["evicted"] = bleScanner.getDevicesEvicted();
            doc["result"]["maxDevices"] = bleScanner.getMaxDevices();
            JsonArray arr = doc["result"]["devices"].to<JsonArray>();
            for (const auto& r : reports) {
                if (!macFilter.empty()) {
                    std::string mac = r.mac;
                    for (char& c : mac) c = static_cast<char>(tolower(c));
                    if (mac != macFilter) continue;
                    // Deep fetch: serialise the complete history.
                    JsonObject o = arr.add<JsonObject>();
                    o["mac"]          = r.mac;
                    o["name"]         = r.name;
                    o["rssi"]         = r.rssi;
                    o["services"]     = r.servicesHex;
                    o["manufacturer"] = r.manufacturer;
                    o["connectable"]  = r.isConnectable;
                    o["addrType"]     = mcp::blecore::addrTypeName(r.addrType);
                    if (r.extended) {
                        o["extended"] = true;
                        o["phy"] = mcp::blecore::phyName(r.primaryPhy);
                        o["secondaryPhy"] = mcp::blecore::phyName(r.secondaryPhy);
                    }
                    o["count"]        = r.count;
                    if (r.firstSeen != 0) o["firstSeen"] = r.firstSeen;
                    if (r.lastSeen != 0) o["lastSeen"] = r.lastSeen;
                    JsonArray hist = o["payloadHistory"].to<JsonArray>();
                    for (const auto& pl : r.payloadHistory) {
                        hist.add(pl);
                    }
                    break;  // at most one matching device
                }
                if (!svcFilter.empty()) {
                    if (r.servicesHex.find(svcFilter) == std::string::npos) continue;
                }
                if (!mfrFilter.empty()) {
                    std::string mfr = r.manufacturer;
                    for (char& c : mfr) c = static_cast<char>(tolower(c));
                    if (mfr.compare(0, mfrFilter.length(), mfrFilter) != 0) continue;
                }
                if (!prefixFilter.empty()) {
                    std::string mac = r.mac;
                    for (char& c : mac) c = static_cast<char>(tolower(c));
                    if (mac.compare(0, prefixFilter.length(), prefixFilter) != 0) continue;
                }
                JsonObject o = arr.add<JsonObject>();
                o["mac"]          = r.mac;
                o["name"]         = r.name;
                o["rssi"]         = r.rssi;
                o["services"]     = r.servicesHex;
                o["manufacturer"] = r.manufacturer;
                o["connectable"]  = r.isConnectable;
                o["addrType"]     = mcp::blecore::addrTypeName(r.addrType);
                    if (r.extended) {
                        o["extended"] = true;
                        o["phy"] = mcp::blecore::phyName(r.primaryPhy);
                        o["secondaryPhy"] = mcp::blecore::phyName(r.secondaryPhy);
                    }
                o["count"]        = r.count;
                if (r.firstSeen != 0) o["firstSeen"] = r.firstSeen;
                if (r.lastSeen != 0) o["lastSeen"] = r.lastSeen;
                // Quick-look view: only the newest MAX_PAYLOADS_VIEW payloads.
                JsonArray hist = o["payloadHistory"].to<JsonArray>();
                constexpr size_t view = mcp::blecore::MAX_PAYLOADS_VIEW;
                size_t start = r.payloadHistory.size() > view
                                   ? r.payloadHistory.size() - view
                                   : 0;
                for (size_t i = start; i < r.payloadHistory.size(); ++i) {
                    hist.add(r.payloadHistory[i]);
                }
            }
            std::string out; serializeJson(doc, out); return out;
        });

    // ble/scan/payloads — stop scan (if running) and return the MAC-independent
    // payload registry: distinct payloads seen across ALL broadcasters, in
    // first-seen order, with count and first/last seen (ms relative to scan
    // start).  This survives per-MAC MAC-rotation churn (the phone rotates its
    // MAC every ~1s) and device eviction, so a full command surface is captured
    // in a single scan.
    mcpServer.registerMethodHandler("ble/scan/payloads",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            bleScanner.stopScan();
            auto registry = bleScanner.getPayloadRegistry();
            uint64_t startAt = bleScanner.getScanStartedAt();
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            uint32_t dur = bleScanner.getScanDurationMs();
            if (startAt != 0) doc["result"]["scanStartedMs"] = millis() - startAt;
            if (dur != 0 || startAt != 0) doc["result"]["durationMs"] = dur;
            doc["result"]["dropped"] = bleScanner.getRegistryDropped();
            JsonArray arr = doc["result"]["payloads"].to<JsonArray>();
            for (const auto& e : registry) {
                JsonObject o = arr.add<JsonObject>();
                o["payload"]  = e.payload;
                o["count"]    = e.count;
                if (startAt != 0) {
                    o["firstSeen"] = e.firstSeen - startAt;
                    o["lastSeen"]  = e.lastSeen - startAt;
                }
            }
            std::string out; serializeJson(doc, out); return out;
        });

    // ble/scan/poll — live read of the payload registry WITHOUT stopping the
    // scan.  Stateless: returns the full current registry; clients diff by
    // firstSeen.  Meant for continuous scans (durationMs:0) and long captures.
    mcpServer.registerMethodHandler("ble/scan/poll",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            auto registry = bleScanner.getPayloadRegistry();
            uint64_t startAt = bleScanner.getScanStartedAt();
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["scanning"] = bleScanner.isScanning();
            uint32_t dur = bleScanner.getScanDurationMs();
            if (startAt != 0) doc["result"]["scanStartedMs"] = millis() - startAt;
            if (dur != 0 || startAt != 0) doc["result"]["durationMs"] = dur;
            doc["result"]["dropped"] = bleScanner.getRegistryDropped();
            JsonArray arr = doc["result"]["payloads"].to<JsonArray>();
            for (const auto& e : registry) {
                JsonObject o = arr.add<JsonObject>();
                o["payload"]  = e.payload;
                o["count"]    = e.count;
                if (startAt != 0) {
                    o["firstSeen"] = e.firstSeen - startAt;
                    o["lastSeen"]  = e.lastSeen - startAt;
                }
            }
            std::string out; serializeJson(doc, out); return out;
        });

    // ble/scan/stop — stop a continuous scan early.
    mcpServer.registerMethodHandler("ble/scan/stop",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            bleScanner.stopScan();
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["ok"] = true;
            std::string out; serializeJson(doc, out); return out;
        });

    // ble/connect — begin an asynchronous GATT connect to a peer MAC.  The
    // attempt completes in the background within `timeoutMs`; poll the result
    // via ble/connect/results.
    mcpServer.registerMethodHandler("ble/connect",
        [](uint8_t cid, uint32_t id, const JsonObject& p) -> std::string {
            std::string mac;
            if (p["mac"].is<const char*>()) mac = p["mac"].as<const char*>();
            // 10 s default: a connect needs one connectable advertisement to
            // land in the initiator scan window, and peripherals advertising
            // at ~1 s intervals (e.g. BlueZ defaults) often need 5-10 s (#27).
            uint32_t timeoutMs = p["timeoutMs"] | 10000u;
            int addrType = -1;  // default: type recorded by the last scan
            if (p["addrType"].is<const char*>()) {
                uint8_t t = 0;
                if (!mcp::blecore::parseAddrType(p["addrType"].as<const char*>(), t)) {
                    JsonDocument doc;
                    doc["jsonrpc"] = "2.0";
                    doc["id"]      = id;
                    doc["error"]["code"]    = -32602;
                    doc["error"]["message"] =
                        "Invalid params: addrType must be public|random|rpa-public|rpa-random";
                    std::string out; serializeJson(doc, out); return out;
                }
                addrType = t;
            }
            unsigned oct[6];
            char trailing;
            if (mac.empty() ||
                sscanf(mac.c_str(), "%x:%x:%x:%x:%x:%x%c", &oct[0], &oct[1], &oct[2],
                       &oct[3], &oct[4], &oct[5], &trailing) != 6) {
                JsonDocument doc;
                doc["jsonrpc"] = "2.0";
                doc["id"]      = id;
                doc["error"]["code"]    = -32602;
                doc["error"]["message"] =
                    "Invalid params: mac required as aa:bb:cc:dd:ee:ff";
                std::string out; serializeJson(doc, out); return out;
            }
            // Already connecting/connected/enumerating/closing, or blocked by
            // OTA: structured -32010 with the GATT state and resolve method.
            auto decision = featureRegistry.checkStart("ble.central.gatt");
            if (!decision.ok()) return mcp::features::decisionError(id, decision);
            if (!bleScanner.connect(mac, timeoutMs, addrType)) {
                decision = featureRegistry.checkStart("ble.central.gatt");
                if (!decision.ok()) return mcp::features::decisionError(id, decision);
                return mcp::features::notReadyError(id, "ble.central.gatt",
                                                    "connect could not be started", "");
            }
            featureRegistry.setOwner("ble.central.gatt", cid);
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["started"]    = true;
            doc["result"]["connecting"] = bleScanner.isConnecting();
            doc["result"]["connected"]  = bleScanner.isConnected();
            doc["result"]["addrType"] =
                mcp::blecore::addrTypeName(bleScanner.getPeerAddrType());
            std::string out; serializeJson(doc, out); return out;
        });

    // ble/connect/results — poll the outcome of the last async connect.
    mcpServer.registerMethodHandler("ble/connect/results",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["connecting"] = bleScanner.isConnecting();
            doc["result"]["connected"]  = bleScanner.isConnected();
            if (bleScanner.isConnected()) doc["result"]["mtu"] = bleScanner.getMtu();
            std::string out; serializeJson(doc, out); return out;
        });

    // ble/disconnect — drop the GATT link.
    mcpServer.registerMethodHandler("ble/disconnect",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            bleScanner.disconnect();
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["ok"] = true;
            std::string out; serializeJson(doc, out); return out;
        });

    // ble/services/start — enumerate services/characteristics of the connected
    // device, read readable values, subscribe to notifiable characteristics.
    // Returns immediately; notified values arrive via ble/services/results.
    mcpServer.registerMethodHandler("ble/services/start",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            using namespace mcp::features;
            // Blocked by a conflicting feature (OTA)?
            Decision d = featureRegistry.checkStart("ble.central.gatt");
            if (!d.ok() && d.blockedBy != "ble.central.gatt") return decisionError(id, d);
            auto gs = bleScanner.getGattState();
            if (gs == mcp::gattcore::GattState::Idle)
                return notReadyError(id, "ble.central.gatt", "not connected", "ble/connect");
            if (gs == mcp::gattcore::GattState::Connecting)
                return notReadyError(id, "ble.central.gatt", "connect in progress",
                                     "ble/connect/results");
            if (gs == mcp::gattcore::GattState::Closing)
                return notReadyError(id, "ble.central.gatt", "link closing", "ble/connect");
            if (bleScanner.isEnumerating()) {
                Decision busy;
                busy.kind      = Decision::Kind::Busy;
                busy.feature   = "ble.central.gatt";
                busy.blockedBy = "ble.central.gatt";
                busy.state     = mcp::gattcore::gattStateName(gs);
                busy.owner     = featureRegistry.owner("ble.central.gatt");
                busy.resolve   = "ble/services/results";
                return busyError(id, busy);
            }
            auto services = bleScanner.getServicesStart();
            return buildServicesResponse(id, services, bleScanner.isConnected());
        });

    // ble/services/results — wait up to notifyCaptureMs for notified values,
    // then return the (possibly updated) enumeration.
    mcpServer.registerMethodHandler("ble/services/results",
        [](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            uint32_t captureMs = p["notifyCaptureMs"] | 3000u;
            auto services = bleScanner.getServicesResults(captureMs);
            return buildServicesResponse(id, services, bleScanner.isConnected());
        });

    // ble/services/stop — unsubscribe from all notifiable characteristics.
    mcpServer.registerMethodHandler("ble/services/stop",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            bleScanner.getServicesStop();
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["ok"] = true;
            std::string out; serializeJson(doc, out); return out;
        });

    // --- GATT write / subscribe (issue #14) --------------------------------
    // Errors use the structured shapes of #15: -32013 not ready, -32010 busy.
    auto bleErr = [](uint32_t id, int code, const char* message, const std::string& reason,
                     const char* resolve) -> std::string {
        JsonDocument doc;
        doc["jsonrpc"] = "2.0";
        doc["id"] = id;
        doc["error"]["code"] = code;
        doc["error"]["message"] = message;
        JsonObject data = doc["error"]["data"].to<JsonObject>();
        data["feature"] = "ble.central.gatt";
        data["reason"]  = reason;
        if (resolve) data["resolve"] = resolve;
        std::string out; serializeJson(doc, out); return out;
    };
    auto invalidParams = [](uint32_t id, const std::string& msg) -> std::string {
        JsonDocument doc;
        doc["jsonrpc"] = "2.0";
        doc["id"] = id;
        doc["error"]["code"] = -32602;
        doc["error"]["message"] = "Invalid params: " + msg;
        std::string out; serializeJson(doc, out); return out;
    };
    // Resolve params.handle | params.uuid against the last enumeration.
    // Returns "" and fills `ref`, or an error response.
    auto resolveChar = [invalidParams, bleErr](uint32_t id, const JsonObject& p,
                                               mcp::gattops::CharRef& ref) -> std::string {
        if (otaManager.isUpdating()) {
            // Same refusal ble/connect gets while a firmware image is written.
            mcp::features::Decision d;
            d.kind = mcp::features::Decision::Kind::Busy;
            d.feature = "ble.central.gatt";
            d.blockedBy = "ota";
            d.state = "flashing";
            return mcp::features::busyError(id, d);
        }
        if (!bleScanner.isConnected())
            return bleErr(id, -32013, "Feature not ready", "not connected", "ble/connect");
        uint16_t handle = p["handle"] | 0u;
        std::string uuid = p["uuid"] | "";
        if (handle == 0 && uuid.empty()) return invalidParams(id, "handle or uuid required");
        auto services = bleScanner.getServices();
        if (services.empty())
            return bleErr(id, -32013, "Feature not ready", "services not enumerated",
                          "ble/services/start");
        std::vector<uint16_t> candidates;
        auto r = mcp::gattops::resolveCharacteristic(services, handle, uuid, ref, candidates);
        if (r == mcp::gattops::Resolve::NotFound)
            return invalidParams(id, "no such characteristic on the connected device");
        if (r == mcp::gattops::Resolve::Ambiguous) {
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["error"]["code"] = -32602;
            doc["error"]["message"] = "Invalid params: uuid matches several characteristics; pass handle";
            JsonArray c = doc["error"]["data"]["handles"].to<JsonArray>();
            for (uint16_t h : candidates) c.add(h);
            std::string out; serializeJson(doc, out); return out;
        }
        return std::string();
    };

    // ble/write — write a characteristic value; waits for the write response.
    mcpServer.registerMethodHandler("ble/write",
        [resolveChar, invalidParams, bleErr](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            mcp::gattops::CharRef ref;
            std::string e = resolveChar(id, p, ref);
            if (!e.empty()) return e;
            std::vector<uint8_t> value;
            std::string perr;
            if (!mcp::gattops::parseHexBytes(p["value"] | "", value, perr))
                return invalidParams(id, "value: " + perr);
            bool withResponse = p["withResponse"] | true;
            const char* need = withResponse ? "write" : "write-no-response";
            if (!mcp::gattops::hasProperty(ref.properties, need)) {
                JsonDocument doc;
                doc["jsonrpc"] = "2.0";
                doc["id"] = id;
                doc["error"]["code"] = -32602;
                doc["error"]["message"] = std::string("Invalid params: characteristic does not support ") + need;
                doc["error"]["data"]["properties"] = ref.properties;
                std::string out; serializeJson(doc, out); return out;
            }
            // Without a response a value must fit one packet (MTU - 3); with a
            // response Bluedroid splits longer values into a long write.
            const uint16_t mtu = bleScanner.getMtu();
            if (!withResponse && value.size() > mcp::gattcore::maxWriteNoResponse(mtu)) {
                JsonDocument doc;
                doc["jsonrpc"] = "2.0";
                doc["id"] = id;
                doc["error"]["code"] = -32602;
                doc["error"]["message"] =
                    "Invalid params: value longer than MTU - 3; write with withResponse: true";
                doc["error"]["data"]["mtu"] = mtu;
                doc["error"]["data"]["maxBytes"] = mcp::gattcore::maxWriteNoResponse(mtu);
                std::string out; serializeJson(doc, out); return out;
            }
            std::string werr;
            if (!bleScanner.writeStart(ref.handle, value, withResponse, werr)) {
                if (werr == "a write is already in progress")
                    return bleErr(id, -32010, "Feature busy", werr, nullptr);
                return bleErr(id, -32013, "Feature not ready", werr, nullptr);
            }
            uint32_t timeoutMs = p["timeoutMs"] | 2000u;
            if (timeoutMs > 5000) timeoutMs = 5000;  // blocks the MCP task
            int status = 0;
            auto st = bleScanner.getWriteResult(status);
            for (uint32_t waited = 0;
                 st == mcp::BLEScanner::WriteState::Pending && waited < timeoutMs; waited += 20) {
                delay(20);
                st = bleScanner.getWriteResult(status);
            }
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            if (st == mcp::BLEScanner::WriteState::Ok) {
                doc["result"]["ok"]           = true;
                doc["result"]["handle"]       = ref.handle;
                doc["result"]["uuid"]         = ref.uuid;
                doc["result"]["bytes"]        = value.size();
                doc["result"]["withResponse"] = withResponse;
            } else {
                doc["error"]["code"] = -32000;
                doc["error"]["message"] = st == mcp::BLEScanner::WriteState::Pending
                                              ? "GATT write timed out" : "GATT write failed";
                doc["error"]["data"]["handle"] = ref.handle;
                if (status) doc["error"]["data"]["gattStatus"] = status;
            }
            std::string out; serializeJson(doc, out); return out;
        });

    // ble/subscribe — enable notifications (or indications) on one
    // characteristic.  Values are pushed to this client as
    // notifications/ble/value (WebSocket) or collected with ble/notifications.
    mcpServer.registerMethodHandler("ble/subscribe",
        [resolveChar, invalidParams, bleErr](uint8_t cid, uint32_t id, const JsonObject& p) -> std::string {
            mcp::gattops::CharRef ref;
            std::string e = resolveChar(id, p, ref);
            if (!e.empty()) return e;
            bool canNotify   = mcp::gattops::hasProperty(ref.properties, "notify");
            bool canIndicate = mcp::gattops::hasProperty(ref.properties, "indicate");
            if (!canNotify && !canIndicate)
                return invalidParams(id, "characteristic supports neither notify nor indicate");
            bool indicate = p["indicate"].is<bool>() ? p["indicate"].as<bool>() : !canNotify;
            if (indicate && !canIndicate) return invalidParams(id, "characteristic does not support indicate");
            if (!indicate && !canNotify) return invalidParams(id, "characteristic does not support notify");
            const uint32_t gen = mcpServer.clientGeneration(cid);
            std::string serr;
            if (!bleScanner.subscribe(ref.handle, ref.uuid, indicate, serr)) {
                if (serr == "too many subscriptions")
                    return bleErr(id, -32012, "Resource limit", serr, "ble/unsubscribe");
                return bleErr(id, -32013, "Feature not ready", serr, nullptr);
            }
            if (bleNotifyOwner != cid || bleNotifyOwnerGen != gen) {
                // A new subscriber never sees values queued for the previous one.
                uint32_t ignored = 0;
                bleScanner.drainNotifications(ignored);
            }
            bleNotifyOwner = cid;
            bleNotifyOwnerGen = gen;
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["subscribed"] = true;
            doc["result"]["handle"]     = ref.handle;
            doc["result"]["uuid"]       = ref.uuid;
            doc["result"]["mode"]       = indicate ? "indicate" : "notify";
            doc["result"]["delivery"]   = cid < mcp::MCP_HTTP_CLIENT_BASE
                                              ? "push" : "poll";
            std::string out; serializeJson(doc, out); return out;
        });

    mcpServer.registerMethodHandler("ble/unsubscribe",
        [resolveChar, bleErr](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            mcp::gattops::CharRef ref;
            std::string e = resolveChar(id, p, ref);
            if (!e.empty()) return e;
            std::string uerr;
            if (!bleScanner.unsubscribe(ref.handle, uerr))
                return bleErr(id, -32013, "Feature not ready", uerr, nullptr);
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["subscribed"] = false;
            doc["result"]["handle"]     = ref.handle;
            std::string out; serializeJson(doc, out); return out;
        });

    // ble/notifications — values notified since the last call (for clients
    // that cannot receive pushes, e.g. Streamable HTTP sessions).
    mcpServer.registerMethodHandler("ble/notifications",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            uint32_t dropped = 0;
            auto events = bleScanner.drainNotifications(dropped);
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["connected"] = bleScanner.isConnected();
            doc["result"]["dropped"]   = dropped;
            JsonArray subs = doc["result"]["subscriptions"].to<JsonArray>();
            for (uint16_t h : bleScanner.liveSubscriptions()) subs.add(h);
            JsonArray arr = doc["result"]["values"].to<JsonArray>();
            for (const auto& ev : events) {
                JsonObject o = arr.add<JsonObject>();
                o["handle"]    = ev.handle;
                o["uuid"]      = ev.uuid;
                o["valueHex"]  = ev.valueHex;
                o["valueText"] = mcp::blecore::hexToAscii(ev.valueHex);
                o["ts"]        = ev.timestampMs;
                o["length"]    = ev.length;
                if (ev.truncated) o["truncated"] = true;
            }
            std::string out; serializeJson(doc, out); return out;
        });

    // --- Pairing and bonding (issue #24) -----------------------------------
    // ble/pair — encrypt the link, pairing (and bonding) first unless a bond
    // exists.  Asynchronous: poll ble/pair/results.
    mcpServer.registerMethodHandler("ble/pair",
        [invalidParams, bleErr](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            if (otaManager.isUpdating()) {
                mcp::features::Decision d;
                d.kind = mcp::features::Decision::Kind::Busy;
                d.feature = "ble.central.gatt";
                d.blockedBy = "ota";
                d.state = "flashing";
                return mcp::features::busyError(id, d);
            }
            mcp::blesec::PairOptions o;
            o.mitm = p["mitm"] | false;
            o.confirm = p["confirm"] | false;
            if (!p["passkey"].isNull()) {
                if (!p["passkey"].is<uint32_t>() || p["passkey"].as<uint32_t>() > mcp::blesec::MAX_PASSKEY)
                    return invalidParams(id, "passkey must be an integer 0-999999");
                o.hasPasskey = true;
                o.passkey = p["passkey"].as<uint32_t>();
            }
            o.ioCap = mcp::blesec::defaultIoCap(o.hasPasskey, o.confirm);
            if (p["iocap"].is<const char*>() && !mcp::blesec::parseIoCap(p["iocap"].as<const char*>(), o.ioCap))
                return invalidParams(id, "iocap must be none|display|display-yesno|keyboard|keyboard-display");
            if (!bleScanner.isConnected())
                return bleErr(id, -32013, "Feature not ready", "not connected", "ble/connect");
            std::string err;
            bool existing = false;
            if (!bleScanner.startPair(o, err, existing)) {
                if (err == "pairing in progress")
                    return bleErr(id, -32010, "Feature busy", err, "ble/pair/results");
                return bleErr(id, -32013, "Feature not ready", err, nullptr);
            }
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["started"]      = true;
            doc["result"]["existingBond"] = existing;
            doc["result"]["iocap"]        = mcp::blesec::ioCapName(o.ioCap);
            doc["result"]["mitm"]         = o.mitm;
            std::string out; serializeJson(doc, out); return out;
        });

    mcpServer.registerMethodHandler("ble/pair/results",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            auto st = bleScanner.pairStatus();
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            JsonObject r = doc["result"].to<JsonObject>();
            r["state"]         = mcp::blesec::pairStateName(st.state);
            r["connected"]     = bleScanner.isConnected();
            r["encrypted"]     = st.encrypted;
            r["bonded"]        = st.bonded;
            r["authenticated"] = st.authenticated;
            r["existingBond"]  = st.existingBond;
            if (st.state == mcp::blesec::PairState::Failed) {
                if (st.timedOut) {
                    r["reason"] = "timeout";
                } else if (st.failReason) {
                    r["reason"] = mcp::blesec::pairFailReasonName(st.failReason);
                    r["reasonCode"] = st.failReason;
                }
            }
            if (st.hasDisplayPasskey) r["passkey"] = st.displayPasskey;      // type this on the peer
            if (st.hasCompareValue)   r["compareValue"] = st.compareValue;   // numeric comparison
            if (st.state == mcp::blesec::PairState::Pairing) {
                if (st.needsPasskey) r["needs"] = "passkey";   // answer with ble/pair/passkey
                else if (st.needsConfirm) r["needs"] = "confirm";  // ble/pair/confirm
            }
            std::string out; serializeJson(doc, out); return out;
        });

    // ble/pair/passkey — enter the passkey the peripheral displays.
    mcpServer.registerMethodHandler("ble/pair/passkey",
        [invalidParams, bleErr](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            if (!p["passkey"].is<uint32_t>() || p["passkey"].as<uint32_t>() > mcp::blesec::MAX_PASSKEY)
                return invalidParams(id, "passkey must be an integer 0-999999");
            std::string err;
            if (!bleScanner.answerPasskey(p["passkey"].as<uint32_t>(), err))
                return bleErr(id, -32013, "Feature not ready", err, "ble/pair");
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["ok"] = true;
            std::string out; serializeJson(doc, out); return out;
        });

    // ble/pair/confirm — answer a numeric comparison (compareValue matches
    // what the peripheral shows: accept true).
    mcpServer.registerMethodHandler("ble/pair/confirm",
        [invalidParams, bleErr](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            if (!p["accept"].is<bool>()) return invalidParams(id, "accept (boolean) required");
            std::string err;
            if (!bleScanner.answerConfirm(p["accept"].as<bool>(), err))
                return bleErr(id, -32013, "Feature not ready", err, "ble/pair");
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["ok"] = true;
            std::string out; serializeJson(doc, out); return out;
        });

    mcpServer.registerMethodHandler("ble/bonds/list",
        [](uint8_t, uint32_t id, const JsonObject&) -> std::string {
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            JsonArray a = doc["result"]["bonds"].to<JsonArray>();
            for (const auto& b : bleScanner.bondedDevices()) {
                JsonObject o = a.add<JsonObject>();
                o["mac"] = b.first;
                o["addrType"] = mcp::blecore::addrTypeName(b.second);
            }
            std::string out; serializeJson(doc, out); return out;
        });

    mcpServer.registerMethodHandler("ble/bonds/clear",
        [invalidParams](uint8_t, uint32_t id, const JsonObject& p) -> std::string {
            std::string mac;
            if (p["mac"].is<const char*>()) {
                mac = p["mac"].as<const char*>();
                for (auto& ch : mac) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
                unsigned o[6];
                char t;
                if (sscanf(mac.c_str(), "%x:%x:%x:%x:%x:%x%c", &o[0], &o[1], &o[2], &o[3], &o[4], &o[5], &t) != 6)
                    return invalidParams(id, "mac must be aa:bb:cc:dd:ee:ff");
            }
            JsonDocument doc;
            doc["jsonrpc"] = "2.0";
            doc["id"] = id;
            doc["result"]["removed"] = bleScanner.removeBonds(mac);
            std::string out; serializeJson(doc, out); return out;
        });
#endif // BOARD_HAS_BLE

    // Expose the methods above as MCP tools (tools/list, tools/call).
    mcp::registerMcpTools(mcpServer);

    // Create MCP task
    xTaskCreatePinnedToCore(
        mcpTask,
        "MCPTask",
        8192,
        nullptr,
        1,
        &mcpTaskHandle,
        1  // Run on core 1
    );
}

void loop() {
    // Network and MCP handling run in their own tasks; the loop task serves
    // the serial console (credential management needs physical access).
    static String line;
    while (Serial.available()) {
        char c = static_cast<char>(Serial.read());
        if (c == '\r') continue;
        if (c == '\n') {
            handleSerialCommand(line);
            line = "";
        } else if (line.length() < 128) {
            line += c;
        }
    }
#ifdef BOARD_ESP32MCP_BOARD
    // VIN: divider on for ~5 ms per sample, so sample here (not on the MCP task).
    static uint32_t lastVin = 0;
    if (millis() - lastVin >= 5000) {
        lastVin = millis();
        mcpBoard.sampleVin();
    }
#endif
    // Light-sleep locks, the deep-sleep policy; may not return (deep sleep).
    static uint32_t lastPower = 0;
    if (millis() - lastPower >= 1000) {
        lastPower = millis();
        powerMgr.service();
    }
    delay(20);
}