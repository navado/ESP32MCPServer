// MCP tool catalogue (issue #13): exposes the device's JSON-RPC methods as
// tools so LLM clients discover them through tools/list.
//
// Every tool wraps an existing method (same parameters, same result) and
// inherits its authorization.  Tools whose method is not registered on this
// build (e.g. BLE on 4 MB boards) are hidden from tools/list automatically.
// Schemas are string literals: they stay in flash and are embedded verbatim.

#include "McpTools.h"

namespace mcp {

namespace {

const char kEmpty[] = R"J({"type":"object","properties":{},"additionalProperties":false})J";

const char kSensorsRead[] = R"J({"type":"object","properties":{
"sensorId":{"type":"string","description":"Sensor id from sensors_scan, e.g. bme280_0x76. Omit to read every sensor."}},
"additionalProperties":false})J";

const char kBusHistoryRead[] = R"J({"type":"object","properties":{
"type":{"type":"string","enum":["can","nmea","nmea2000","obdii"],"default":"can","description":"Which bus history buffer to read"},
"limit":{"type":"integer","minimum":0,"description":"Newest N entries; 0 or omitted = all stored"}},
"additionalProperties":false})J";

const char kBusHistoryConfigSet[] = R"J({"type":"object","properties":{
"canFrameCount":{"type":"integer","minimum":0},
"nmeaLineCount":{"type":"integer","minimum":0},
"nmea2000Count":{"type":"integer","minimum":0},
"obdiiCount":{"type":"integer","minimum":0},
"ramBudgetBytes":{"type":"integer","minimum":0,"description":"0 = size automatically from free heap"},
"safetyMarginBytes":{"type":"integer","minimum":0}},
"additionalProperties":false})J";

const char kBusesCanRead[] = R"J({"type":"object","properties":{
"durationMs":{"type":"integer","minimum":0,"maximum":5000,"default":1000,"description":"How long to listen"},
"mode":{"type":"string","enum":["parsed","raw"],"default":"parsed","description":"parsed: OBD-II / NMEA 2000 decoded, other frames raw"},
"maxFrames":{"type":"integer","minimum":1,"maximum":500,"default":200}},
"additionalProperties":false})J";

const char kBusesSerialRead[] = R"J({"type":"object","properties":{
"durationMs":{"type":"integer","minimum":0,"maximum":5000,"default":1000,"description":"How long to listen"},
"mode":{"type":"string","enum":["parsed","raw"],"default":"parsed","description":"parsed: NMEA 0183 decoded"},
"maxLines":{"type":"integer","minimum":1,"maximum":200,"default":100}},
"additionalProperties":false})J";

const char kBusesCanConfig[] = R"J({"type":"object","properties":{
"bitrate":{"oneOf":[{"type":"integer","enum":[125000,250000,500000,1000000]},{"type":"string","enum":["auto"]}],"description":"Persisted across reboots. \"auto\" (the default) listens at 250k, 500k, then 1M for 2 s each and keeps the first rate with valid traffic; if none has any, reads report bitrate not detected until a rate is set"},
"listenOnly":{"type":"boolean","description":"false = normal mode (ACKs and can transmit). Every boot starts listen-only. The TX-EN switch can force listen-only."}},
"additionalProperties":false})J";

const char kBusesCanSend[] = R"J({"type":"object","properties":{
"id":{"type":"integer","minimum":0,"maximum":536870911,"description":"CAN identifier"},
"extended":{"type":"boolean","description":"29-bit identifier (default: id > 0x7FF)"},
"rtr":{"type":"boolean","default":false},
"data":{"type":"string","description":"Up to 8 bytes as hex, e.g. \"02010c\""}},
"required":["id"],"additionalProperties":false})J";

const char kBusesSerialConfig[] = R"J({"type":"object","properties":{
"baud":{"type":"integer","minimum":1200,"maximum":921600,"description":"4800 for NMEA 0183, 38400 for AIS"},
"invertRx":{"type":"boolean","description":"Invert RX polarity"},
"invertTx":{"type":"boolean","description":"Invert TX polarity"}},
"additionalProperties":false})J";

const char kQwiicPower[] = R"J({"type":"object","properties":{
"action":{"type":"string","enum":["on","off","cycle"],"default":"cycle"},
"offMs":{"type":"integer","minimum":10,"maximum":5000,"default":200,"description":"Off time for cycle"}},
"additionalProperties":false})J";

const char kPowerConfig[] = R"J({"type":"object","properties":{
"mode":{"type":"string","enum":["performance","balanced","low"],"description":"performance: 240 MHz, no power save. balanced (default): 80-240 MHz frequency scaling and WiFi modem sleep. low: balanced plus automatic light sleep whenever every task is idle (CAN and the serial bus keep it awake while they run)"},
"sleep":{"type":"string","enum":["auto","never"],"description":"Deep sleep when the engine is off (boards with a VIN wake comparator: ESP32MCPBoard OBD)"},
"chargingVin":{"type":"number","minimum":12.5,"maximum":15,"description":"VIN at or above this = alternator charging: stay awake (default 13.2)"},
"lowBatteryVin":{"type":"number","minimum":10.5,"maximum":12.6,"description":"Below this for lowBatteryHoldMs: sleep at once, wake only on engine start or the poll timer (default 11.8)"},
"idleBeforeSleepMs":{"type":"integer","minimum":10000,"description":"Engine off this long (and CAN / clients quiet) before sleeping (default 300000)"},
"wakeGraceMs":{"type":"integer","minimum":10000,"description":"Same, after a wake that was not a power-on (default 60000)"},
"canQuietMs":{"type":"integer","minimum":1000},"clientQuietMs":{"type":"integer","minimum":1000},
"lowBatteryHoldMs":{"type":"integer","minimum":1000},
"pollMs":{"type":"integer","minimum":60000,"description":"Timer wake while asleep (default 1800000)"},
"maxQuietCanWakes":{"type":"integer","minimum":1,"maximum":20,"description":"CAN wakes in a row with no charging or client before CAN wake is disarmed (default 3)"}},
"additionalProperties":false})J";

const char kMetricsList[] = R"J({"type":"object","properties":{
"category":{"type":"string","description":"Only metrics in this category"}},
"additionalProperties":false})J";

const char kMetricsGet[] = R"J({"type":"object","properties":{
"name":{"type":"string","description":"Metric name from metrics_list. Omit for all metrics."}},
"additionalProperties":false})J";

const char kMetricsHistory[] = R"J({"type":"object","properties":{
"name":{"type":"string","description":"Metric name from metrics_list"},
"seconds":{"type":"integer","minimum":1,"default":3600,"description":"Look-back window"}},
"required":["name"],"additionalProperties":false})J";

const char kBleScan[] = R"J({"type":"object","properties":{
"durationMs":{"type":"integer","minimum":0,"default":5000,"description":"Scan length; 0 = continuous until ble_scan_stop"},
"minRssi":{"type":"integer","maximum":0,"description":"Only store devices at least this strong (dBm)"},
"manufacturerId":{"type":"string","description":"Hex prefix of manufacturer data, company id little-endian (0xDEAD -> \"adde\")"},
"serviceUuid":{"type":"string","description":"Only store devices advertising this service UUID"},
"macPrefix":{"type":"string","description":"Only store devices whose MAC starts with this, e.g. \"aa:bb:cc\""}},
"additionalProperties":false})J";

const char kBleScanResults[] = R"J({"type":"object","properties":{
"mac":{"type":"string","description":"Return only this device, with its full payload history"},
"serviceUuid":{"type":"string"},
"manufacturerId":{"type":"string"},
"macPrefix":{"type":"string"}},
"additionalProperties":false})J";

const char kBleConnect[] = R"J({"type":"object","properties":{
"mac":{"type":"string","pattern":"^[0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5}$","description":"Peer address aa:bb:cc:dd:ee:ff"},
"timeoutMs":{"type":"integer","minimum":1,"default":10000,"description":"Give up after this long. Peripherals that advertise slowly (about once a second) often need 5-10 s"},
"addrType":{"type":"string","enum":["public","random","rpa-public","rpa-random"],"description":"Default: the type seen in the last scan (public if not seen)"}},
"required":["mac"],"additionalProperties":false})J";

const char kBleServicesResults[] = R"J({"type":"object","properties":{
"notifyCaptureMs":{"type":"integer","minimum":0,"maximum":10000,"default":3000,"description":"How long to collect notified values"}},
"additionalProperties":false})J";

const char kBleCharRef[] = R"J({"type":"object","properties":{
"handle":{"type":"integer","minimum":1,"maximum":65535,"description":"Characteristic handle from ble_services_results"},
"uuid":{"type":"string","description":"Characteristic UUID (if unique on the device)"}},
"additionalProperties":false})J";

const char kBlePair[] = R"J({"type":"object","properties":{
"mitm":{"type":"boolean","default":false,"description":"Require an authenticated (MITM-protected) key; needs passkey or confirm"},
"passkey":{"type":"integer","minimum":0,"maximum":999999,"description":"Passkey: the one the peripheral displays, or (iocap display) the one we show for it to enter"},
"confirm":{"type":"boolean","default":false,"description":"Accept a numeric comparison (check compareValue against the peer's display)"},
"iocap":{"type":"string","enum":["none","display","display-yesno","keyboard","keyboard-display"],"description":"Our IO capability. Default: keyboard with passkey, display-yesno with confirm, else none (Just Works)"}},
"additionalProperties":false})J";

const char kBlePairPasskey[] = R"J({"type":"object","properties":{
"passkey":{"type":"integer","minimum":0,"maximum":999999,"description":"The passkey the peripheral displays"}},
"required":["passkey"],"additionalProperties":false})J";

const char kBlePairConfirm[] = R"J({"type":"object","properties":{
"accept":{"type":"boolean","description":"true if compareValue matches the number the peripheral shows"}},
"required":["accept"],"additionalProperties":false})J";

const char kBleBondsClear[] = R"J({"type":"object","properties":{
"mac":{"type":"string","pattern":"^[0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5}$","description":"Remove only this peer's bond; omit to remove all"}},
"additionalProperties":false})J";

const char kBleWrite[] = R"J({"type":"object","properties":{
"handle":{"type":"integer","minimum":1,"maximum":65535,"description":"Characteristic handle from ble_services_results"},
"uuid":{"type":"string","description":"Characteristic UUID (if unique on the device)"},
"value":{"type":"string","description":"Bytes to write as hex, e.g. \"01ff\" or \"01:ff\" (max 512 bytes)"},
"withResponse":{"type":"boolean","default":true,"description":"Write request (acknowledged) or write command (no response)"},
"timeoutMs":{"type":"integer","minimum":1,"maximum":5000,"default":2000}},
"required":["value"],"additionalProperties":false})J";

const char kBleSubscribe[] = R"J({"type":"object","properties":{
"handle":{"type":"integer","minimum":1,"maximum":65535,"description":"Characteristic handle from ble_services_results"},
"uuid":{"type":"string","description":"Characteristic UUID (if unique on the device)"},
"indicate":{"type":"boolean","description":"Use indications instead of notifications (default: notify when supported)"}},
"additionalProperties":false})J";

ToolDef tool(const char* name, const char* title, const char* method, const char* schema,
             const char* description, bool readOnly, bool destructive, bool idempotent,
             bool openWorld) {
    ToolDef t;
    t.name        = name;
    t.title       = title;
    t.method      = method;
    t.inputSchema = schema;
    t.description = description;
    t.readOnly    = readOnly;
    t.destructive = destructive;
    t.idempotent  = idempotent;
    t.openWorld   = openWorld;
    return t;
}

}  // namespace

void registerMcpTools(MCPServer& s) {
    //                 name                     title                         method                    schema
    s.registerTool(tool("sensors_scan", "Scan I2C sensors", "sensors/i2c/scan", kEmpty,
        "Probe the I2C bus and list the sensors found, with their ids and parameters. "
        "Re-initialises detected sensors.", false, false, true, false));
    s.registerTool(tool("sensors_read", "Read sensors", "sensors/read", kSensorsRead,
        "Take a reading from one sensor, or from all sensors.", true, false, false, false));
    s.registerTool(tool("bus_history_read", "Read bus history", "bus/history/read", kBusHistoryRead,
        "Recent CAN frames, NMEA 0183 sentences, NMEA 2000 PGNs or OBD-II values "
        "captured from the vehicle/boat buses.", true, false, false, false));
    s.registerTool(tool("bus_history_config_get", "Get bus history config", "bus/history/config/get",
        kEmpty, "Current bus history buffer sizes and memory budget.", true, false, true, false));
    s.registerTool(tool("bus_history_config_set", "Set bus history config", "bus/history/config/set",
        kBusHistoryConfigSet,
        "Resize the bus history buffers and persist the configuration. Clears the captured "
        "history.", false, true, true, false));
    s.registerTool(tool("buses_can_read", "Read CAN bus", "buses/can/read", kBusesCanRead,
        "Listen to the CAN bus for a moment and return the frames seen: OBD-II and NMEA 2000 "
        "decoded, others raw. Includes bus state (bitrate, mode, error counters).",
        true, false, false, true));
    s.registerTool(tool("buses_serial_read", "Read serial bus", "buses/serial/read", kBusesSerialRead,
        "Listen to the serial bus (UART1, NMEA 0183 by default) for a moment and return the "
        "lines seen, raw or decoded.", true, false, false, true));
    s.registerTool(tool("buses_can_config", "Configure CAN bus", "buses/can/config", kBusesCanConfig,
        "Set the CAN bitrate and listen-only / normal mode. Normal mode makes the device "
        "acknowledge frames on a live vehicle or boat network.", false, false, true, true));
    s.registerTool(tool("buses_can_send", "Send CAN frame", "buses/can/send", kBusesCanSend,
        "Transmit one CAN frame. Needs normal mode and, on ESP32MCPBoard, the TX-EN switch ON "
        "(error txDisabledByHardware otherwise). Acts on a live network.",
        false, true, false, true));
    s.registerTool(tool("buses_serial_config", "Configure serial bus", "buses/serial/config",
        kBusesSerialConfig, "Set the UART1 baud rate and RX / TX polarity (persisted).",
        false, false, true, false));
    s.registerTool(tool("qwiic_power", "Qwiic power", "qwiic/power", kQwiicPower,
        "Switch or power-cycle the Qwiic 3V3 rail (also the I2C pull-ups), then recover the "
        "I2C bus. Run sensors_scan afterwards.", false, false, false, false));
    s.registerTool(tool("power_status", "Power status", "power/status", kEmpty,
        "Runtime power mode, CPU frequency, what blocks light sleep, VIN and power source, and on "
        "the OBD board the deep-sleep state: wake cause, time until sleep, wake-loop guard.",
        true, false, true, false));
    s.registerTool(tool("power_config", "Configure power", "power/config", kPowerConfig,
        "Set the runtime power mode and the deep-sleep policy (persisted). Returns power_status.",
        false, false, true, false));
    s.registerTool(tool("metrics_list", "List metrics", "metrics/list", kMetricsList,
        "Names, types and categories of the device metrics.", true, false, true, false));
    s.registerTool(tool("metrics_get", "Get metrics", "metrics/get", kMetricsGet,
        "Current value of one metric, or of all metrics.", true, false, false, false));
    s.registerTool(tool("metrics_history", "Metric history", "metrics/history", kMetricsHistory,
        "Recorded values of a metric over a time window.", true, false, false, false));
    s.registerTool(tool("system_features", "Device features", "system/features", kEmpty,
        "Which features this board has (BLE, OTA, buses), whether each is idle, active or "
        "blocked and by what, who owns it, and the active memory plan. Check this when a "
        "call fails with 'Feature busy' or 'Feature unavailable'.", true, false, false, false));
    s.registerTool(tool("logs_clear", "Clear metric history", "logs/clear", kEmpty,
        "Delete all recorded metric history.", false, true, true, false));

    // BLE (hidden on builds without BLE: the methods are not registered).
    s.registerTool(tool("ble_scan", "Start BLE scan", "ble/scan", kBleScan,
        "Start a Bluetooth LE advertising scan in the background. Fetch results with "
        "ble_scan_results or ble_scan_poll. Fails with 'Feature busy' if a scan is running.",
        false, false, false, true));
    s.registerTool(tool("ble_scan_poll", "Poll BLE payloads", "ble/scan/poll", kEmpty,
        "Distinct advertising payloads seen so far, without stopping the scan.",
        true, false, false, true));
    s.registerTool(tool("ble_scan_results", "BLE scan results", "ble/scan/results", kBleScanResults,
        "Stop the scan and return the devices found (MAC, name, RSSI, services, "
        "manufacturer data, payload history).", false, false, false, true));
    s.registerTool(tool("ble_scan_payloads", "BLE payload registry", "ble/scan/payloads", kEmpty,
        "Stop the scan and return every distinct advertising payload across all devices, "
        "independent of MAC address rotation.", false, false, false, true));
    s.registerTool(tool("ble_scan_stop", "Stop BLE scan", "ble/scan/stop", kEmpty,
        "Stop a running scan.", false, false, true, false));
    s.registerTool(tool("ble_connect", "Connect to BLE device", "ble/connect", kBleConnect,
        "Open a GATT connection to a peripheral (asynchronous; check with "
        "ble_connect_results).", false, false, false, true));
    s.registerTool(tool("ble_connect_results", "BLE connection state", "ble/connect/results", kEmpty,
        "Whether the last connect is still in progress or connected.", true, false, true, false));
    s.registerTool(tool("ble_services_start", "Enumerate GATT services", "ble/services/start", kEmpty,
        "Discover the connected device's services and characteristics, read readable values "
        "and subscribe to notifications (background; fetch with ble_services_results).",
        false, false, false, true));
    s.registerTool(tool("ble_services_results", "GATT enumeration results", "ble/services/results",
        kBleServicesResults,
        "Wait for the enumeration and notified values, then return services, characteristics "
        "and values.", true, false, false, true));
    s.registerTool(tool("ble_services_stop", "Stop GATT session", "ble/services/stop", kEmpty,
        "Unsubscribe from notifications and close the link.", false, false, true, true));
    s.registerTool(tool("ble_write", "Write BLE characteristic", "ble/write", kBleWrite,
        "Write bytes to a characteristic of the connected device (by handle or UUID from "
        "ble_services_results). Changes the state of a third-party device.",
        false, true, false, true));
    s.registerTool(tool("ble_subscribe", "Subscribe to BLE characteristic", "ble/subscribe",
        kBleSubscribe,
        "Enable notifications or indications on a characteristic. Collect values with "
        "ble_notifications.", false, false, true, true));
    s.registerTool(tool("ble_unsubscribe", "Unsubscribe from BLE characteristic",
        "ble/unsubscribe", kBleCharRef, "Disable notifications on a characteristic.",
        false, false, true, true));
    s.registerTool(tool("ble_notifications", "Read BLE notifications", "ble/notifications",
        kEmpty, "Values notified on subscribed characteristics since the last call.",
        false, false, false, true));
    s.registerTool(tool("ble_pair", "Pair with BLE device", "ble/pair", kBlePair,
        "Encrypt the link to the connected device, pairing and bonding first unless a bond "
        "already exists (needed for characteristics that report needsPairing). Check with "
        "ble_pair_results, then re-run ble_services_start to read encrypted values.",
        false, false, false, true));
    s.registerTool(tool("ble_pair_results", "BLE pairing state", "ble/pair/results", kEmpty,
        "Pairing state of the current link: pairing, paired or failed with a reason; encrypted, "
        "bonded, and a passkey or comparison value to show the user.", true, false, false, false));
    s.registerTool(tool("ble_pair_passkey", "Enter BLE passkey", "ble/pair/passkey", kBlePairPasskey,
        "Enter the passkey the peripheral displays, when ble_pair_results says needs: passkey.",
        false, false, false, true));
    s.registerTool(tool("ble_pair_confirm", "Confirm BLE pairing number", "ble/pair/confirm",
        kBlePairConfirm,
        "Answer a numeric comparison (ble_pair_results says needs: confirm): accept if "
        "compareValue matches the peripheral's display.", false, false, false, true));
    s.registerTool(tool("ble_bonds_list", "List BLE bonds", "ble/bonds/list", kEmpty,
        "Peers this device has bonded with (stored across reboots).", true, false, true, false));
    s.registerTool(tool("ble_bonds_clear", "Remove BLE bonds", "ble/bonds/clear", kBleBondsClear,
        "Forget the bond with one peer, or all bonds.", false, true, true, false));
    s.registerTool(tool("ble_disconnect", "Disconnect BLE device", "ble/disconnect", kEmpty,
        "Drop the GATT connection.", false, false, true, true));
}

} // namespace mcp
