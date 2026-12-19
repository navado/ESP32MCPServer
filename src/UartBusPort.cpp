#include "UartBusPort.h"

#if defined(ESP32) && !defined(NATIVE_TEST)

#include <Arduino.h>
#include <driver/uart.h>

namespace mcp {

bool UartBusPort::begin(const serial::Config& cfg) {
    if (started_) end();
    port_.setRxBufferSize(1024);
    // invert=false: HardwareSerial's invert flag flips TX and RX together.
    port_.begin(cfg.baud, SERIAL_8N1, rx_, tx_, false);
    // RX and TX inversion set separately.
    uint32_t inv = UART_SIGNAL_INV_DISABLE;
    if (cfg.invertRx) inv |= UART_SIGNAL_RXD_INV;
    if (cfg.invertTx) inv |= UART_SIGNAL_TXD_INV;
    uart_set_line_inverse(static_cast<uart_port_t>(uartNum_), inv);
    if (de_ >= 0) {
        pinMode(de_, OUTPUT);
        digitalWrite(de_, LOW);          // receive only until something is sent
    }
    baud_ = cfg.baud;
    started_ = true;
    log_i("[serial] UART%d %u baud%s%s (RX %d, TX %d)", uartNum_, (unsigned)cfg.baud,
          cfg.invertRx ? ", RX inverted" : "", cfg.invertTx ? ", TX inverted" : "", rx_, tx_);
    return true;
}

void UartBusPort::end() {
    if (!started_) return;
    port_.end();
    started_ = false;
}

bool UartBusPort::available() {
    return started_ && (!held_.empty() || port_.available() > 0);
}

int UartBusPort::read() {
    if (!started_) return -1;
    if (!held_.empty()) {
        const int c = static_cast<unsigned char>(held_[0]);
        held_.erase(0, 1);
        return c;
    }
    return port_.read();
}

size_t UartBusPort::readBytes(char* buf, size_t len) {
    if (!started_) return 0;
    size_t n = 0;
    while (n < len && !held_.empty()) {
        buf[n++] = held_[0];
        held_.erase(0, 1);
    }
    while (n < len && port_.available() > 0) {
        int c = port_.read();
        if (c < 0) break;
        buf[n++] = static_cast<char>(c);
    }
    return n;
}

size_t UartBusPort::write(const char* data, size_t len) {
    if (!started_ || len == 0) return 0;
    const bool drop = de_ >= 0 && dropEcho_;
    if (drop) {
        // Keep what the bus sent before we start driving it.
        while (port_.available() > 0 && held_.size() < 1024) held_ += static_cast<char>(port_.read());
    }
    if (de_ >= 0) digitalWrite(de_, HIGH);
    const size_t n = port_.write(reinterpret_cast<const uint8_t*>(data), len);
    port_.flush();                       // wait until the last stop bit is out
    if (drop) {
        // The receiver is always enabled: what arrived while DE was asserted
        // is our echo.  Give the last byte two character times to land.
        delayMicroseconds(2 * 10 * 1000000UL / (baud_ ? baud_ : 4800));
        while (port_.available() > 0) {
            port_.read();
            ++echoDropped_;
        }
    }
    if (de_ >= 0) digitalWrite(de_, LOW);
    return n;
}

void UartBusPort::flush() {
    if (started_) port_.flush();
}

} // namespace mcp

#endif
