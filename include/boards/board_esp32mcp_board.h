#pragma once
// ===============================================================================================
// GENERATED FILE - DO NOT EDIT.
// Source: ESP32MCPBoard/hardware/gen/circuits/{core,lab,marine,obd}.py
// Regenerate: cd ESP32MCPBoard/hardware/gen && ../../.venv/bin/python fwheader.py
// Source hash: 3a7d3bb5d9b59fe4
// ===============================================================================================
//
// ESP32MCPBoard (ESP32-S3-WROOM-1-N16R8): one binary for the lab, marine and obd variants.
// The variant is read at runtime from the GPIO2 ADC strap (see BoardInfo.h). Pins that are not
// connected on every variant are listed in the per-variant presence table below.
// No Arduino includes: native unit tests include this header.

#define BOARD_ESP32MCP_BOARD_HEADER 1
#define BOARD_NAME          "ESP32MCPBoard"
#define BOARD_VARIANT       "esp32s3"   // chip family; the board variant is detected at runtime
#define BOARD_HAS_WIFI      1
#define BOARD_HAS_BLE       1
#define BOARD_HAS_CAN       1
#define BOARD_BUS_HISTORY_HEAP_CAP  (160 * 1024)
#define BOARD_I2C_FREQ      400000UL
#define BOARD_LED_RGB       1
#define BOARD_SERIAL_BAUD   115200
#define BOARD_MCP_PORT      9000
#define BOARD_HTTP_PORT     80

// ── GPIO (from the U1 pin -> net map) ──────────────────────────────────────────────────────────
#define BOARD_PIN_BOOT              0   // BOOT: BOOT button (strap, active low)
#define BOARD_PIN_ADC_VIN           1   // ADC_VIN: VIN sense divider output (ADC1)
#define BOARD_PIN_ADC_ID            2   // ADC_ID: board ID strap (ADC1)
#define BOARD_PIN_STRAP_IO3         3   // STRAP_IO3: JTAG strap, pulled low: do not use
#define BOARD_CAN_TX                4   // CAN_TXD_MCU: TWAI TX (to SW3 pole 1, then transceiver TXD)
#define BOARD_CAN_RX                5   // CAN_RXD: TWAI RX
#define BOARD_PIN_VSENSE_EN         6   // VSENSE_EN: HIGH = VIN divider on
#define BOARD_PIN_TERM_SENSE        7   // TERM_SENSE: LOW = CAN termination ON (SW3 pole 4)
#define BOARD_I2C_SDA               8   // I2C_SDA: Qwiic SDA
#define BOARD_I2C_SCL               9   // I2C_SCL: Qwiic SCL
#define BOARD_PIN_QWIIC_EN         10   // QWIIC_EN: HIGH = Qwiic 3V3 on (TPS2553, pulled down)
// BOARD_PIN_QWIIC_INT: QWIIC_INT is not connected to the module in this revision
// BOARD_PIN_EXP_IO12: EXP_IO12 is not connected to the module in this revision
#define BOARD_PIN_WAKE_N           12   // WAKE_N: OBD wake comparator, LOW = VIN above threshold (12.7-14.1 V spread) [obd only]
#define BOARD_UART2_RX             13   // UART2_RX: UART2 RX (lab TTL, obd K-line) [lab, obd only]
#define BOARD_UART2_TX             14   // UART2_TX_MCU: UART2 TX [lab, obd only]
#define BOARD_PIN_LED_CAN          15   // LED_CAN: CAN LED, active high
#define BOARD_UART1_RX             16   // UART1_RX: UART1 RX (lab RS-485/422, marine 0183 opto) [lab, marine only]
#define BOARD_UART1_TX             17   // UART1_TX_MCU: UART1 TX [lab, marine only]
#define BOARD_PIN_LED_SER          18   // LED_SER: serial LED, active high
#define BOARD_PIN_TXEN_SENSE       21   // TXEN_SENSE: LOW = CAN TX enabled (SW3 pole 2)
#define BOARD_PIN_UART1_DE         38   // UART1_DE: HIGH = RS-485/422 driver on (pulled down) [lab, marine only]
#define BOARD_PIN_CAN_STB          47   // CAN_STB: HIGH = transceiver standby (pulled up); drive LOW
#define BOARD_LED_PIN              48   // LED_DIN_3V3: WS2812 data via level shifter
// BOARD_UART_RX: EXP_RXD0 is not connected to the module in this revision
#define BOARD_UART_TX              43   // EXP_TXD0: UART0 TX (Tag-Connect J4 pad 7)

// Presence of variant-specific nets on the module (1 = connected on that variant)
#define BOARD_PIN_WAKE_N_ON_LAB      0
#define BOARD_PIN_WAKE_N_ON_MARINE   0
#define BOARD_PIN_WAKE_N_ON_OBD      1
#define BOARD_UART2_RX_ON_LAB      1
#define BOARD_UART2_RX_ON_MARINE   0
#define BOARD_UART2_RX_ON_OBD      1
#define BOARD_UART2_TX_ON_LAB      1
#define BOARD_UART2_TX_ON_MARINE   0
#define BOARD_UART2_TX_ON_OBD      1
#define BOARD_UART1_RX_ON_LAB      1
#define BOARD_UART1_RX_ON_MARINE   1
#define BOARD_UART1_RX_ON_OBD      0
#define BOARD_UART1_TX_ON_LAB      1
#define BOARD_UART1_TX_ON_MARINE   1
#define BOARD_UART1_TX_ON_OBD      0
#define BOARD_PIN_UART1_DE_ON_LAB      1
#define BOARD_PIN_UART1_DE_ON_MARINE   1
#define BOARD_PIN_UART1_DE_ON_OBD      0

// ── 3V3 rail: TLV62569, FB R11/R12 ─────────────────────────────────────────────────────────────
#define BOARD_3V3_MV              3318   // 0.6 V * (1 + 453000/100000)

// ── Board ID strap on ADC_ID: R13 from 3V3, R14 to GND (circuits.core.ID_STRAP) ──────────────
// Index order: BOARD_VARIANT_IDX_<NAME>. Expected mV is at the nominal 3V3 above.
#define BOARD_VARIANT_IDX_LAB     0
#define BOARD_STRAP_LAB_NAME       "lab"
#define BOARD_STRAP_LAB_TOP_OHM    560000
#define BOARD_STRAP_LAB_BOTTOM_OHM 100000
#define BOARD_STRAP_LAB_MV         503
#define BOARD_VARIANT_IDX_MARINE  1
#define BOARD_STRAP_MARINE_NAME       "marine"
#define BOARD_STRAP_MARINE_TOP_OHM    330000
#define BOARD_STRAP_MARINE_BOTTOM_OHM 100000
#define BOARD_STRAP_MARINE_MV         772
#define BOARD_VARIANT_IDX_OBD     2
#define BOARD_STRAP_OBD_NAME       "obd"
#define BOARD_STRAP_OBD_TOP_OHM    10000
#define BOARD_STRAP_OBD_BOTTOM_OHM 22000
#define BOARD_STRAP_OBD_MV         2281
#define BOARD_VARIANT_COUNT       3
#define BOARD_STRAP_SETTLE_MS     60     // after boot: 7 tau = 59.4 ms (R13||R14 * C9), floor 50 ms

// ── VIN sense: VIN_P -> Q1 (P-FET, on while VSENSE_EN is HIGH) -> R18 -> ADC_VIN -> R19 -> GND ──
#define BOARD_VIN_DIV_TOP_OHM     150000
#define BOARD_VIN_DIV_BOTTOM_OHM  10000
#define BOARD_VIN_DIV_RATIO       16.000000f   // VIN = ADC * ratio
#define BOARD_VIN_SETTLE_MS       5      // VSENSE_EN high -> sample: 5 tau = 4.7 ms (R18||R19 * C10), floor 5 ms

// ── Front-end capabilities per variant (derived from the populated parts) ──────────────────────
// CAN: CAN transceiver
#define BOARD_CAP_CAN_LAB      1
#define BOARD_CAP_CAN_MARINE   1
#define BOARD_CAP_CAN_OBD      1
// RS485: full-duplex RS-485/422 on UART1
#define BOARD_CAP_RS485_LAB      1
#define BOARD_CAP_RS485_MARINE   0
#define BOARD_CAP_RS485_OBD      0
// OPTO0183: opto-isolated NMEA 0183 listener on UART1 RX
#define BOARD_CAP_OPTO0183_LAB      0
#define BOARD_CAP_OPTO0183_MARINE   1
#define BOARD_CAP_OPTO0183_OBD      0
// TALKER0183: RS-422 NMEA 0183 talker on UART1 TX
#define BOARD_CAP_TALKER0183_LAB      0
#define BOARD_CAP_TALKER0183_MARINE   1
#define BOARD_CAP_TALKER0183_OBD      0
// TTL: level-shifted TTL UART on UART2
#define BOARD_CAP_TTL_LAB      1
#define BOARD_CAP_TTL_MARINE   0
#define BOARD_CAP_TTL_OBD      0
// KLINE: K-line transceiver on UART2 (populated)
#define BOARD_CAP_KLINE_LAB      0
#define BOARD_CAP_KLINE_MARINE   0
#define BOARD_CAP_KLINE_OBD      0
// KLINE_FOOTPRINT: K-line transceiver footprint (DNP)
#define BOARD_CAP_KLINE_FOOTPRINT_LAB      0
#define BOARD_CAP_KLINE_FOOTPRINT_MARINE   0
#define BOARD_CAP_KLINE_FOOTPRINT_OBD      1
// WAKE: VIN wake comparator on GPIO12
#define BOARD_CAP_WAKE_LAB      0
#define BOARD_CAP_WAKE_MARINE   0
#define BOARD_CAP_WAKE_OBD      1

