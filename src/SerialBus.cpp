#include "SerialBus.h"
#include "NMEAParser.h"

namespace mcp {
namespace serial {

bool validBaud(uint32_t b) {
    return b >= 1200 && b <= 921600;
}

void Status::toJson(JsonObject o, bool live) const {
    o["available"] = available;
    o["running"]   = running;
    o["baud"]      = config.baud;
    o["invertRx"]  = config.invertRx;
    o["invertTx"]  = config.invertTx;
    if (live) {
        o["bytes"]      = bytes;
        o["lines"]      = lines;
        o["nmeaLines"]  = nmeaLines;
        o["otherLines"] = otherLines;
        o["overlong"]   = overlong;
        o["txBytes"]    = txBytes;
    }
}

void SerialBus::setAvailable(bool a) {
    std::lock_guard<std::mutex> lk(mu_);
    available_ = a;
}

bool SerialBus::requestConfig(const Config& cfg) {
    if (!validBaud(cfg.baud)) return false;
    std::lock_guard<std::mutex> lk(mu_);
    pending_ = cfg;
    hasPending_ = true;
    return true;
}

Config SerialBus::config() const {
    std::lock_guard<std::mutex> lk(mu_);
    return hasPending_ ? pending_ : config_;
}

void SerialBus::service() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!available_) return;
        if (hasPending_) {
            hasPending_ = false;
            if (running_) drv_.end();
            config_ = pending_;
            running_ = drv_.begin(config_);
            line_.clear();
            truncating_ = false;
        }
        if (!running_) return;
    }
    std::lock_guard<std::mutex> io(ioMu_);
    char buf[128];
    // Bounded per call so one task iteration stays short.
    for (int i = 0; i < 16 && drv_.available(); ++i) {
        size_t n = drv_.readBytes(buf, sizeof(buf));
        if (n == 0) break;
        feed(buf, n);
    }
}

bool SerialBus::write(const std::string& data) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!running_) return false;
    }
    std::lock_guard<std::mutex> io(ioMu_);
    const size_t n = drv_.write(data.data(), data.size());
    std::lock_guard<std::mutex> lk(mu_);
    stats_.txBytes += static_cast<uint32_t>(n);
    return n == data.size();
}

void SerialBus::feed(const char* data, size_t len) {
    std::lock_guard<std::mutex> lk(mu_);
    stats_.bytes += static_cast<uint32_t>(len);
    for (size_t i = 0; i < len; ++i) {
        const char c = data[i];
        if (c == '\n' || c == '\r') {
            if (!line_.empty()) lineComplete();
            line_.clear();
            truncating_ = false;
        } else if (truncating_) {
            // drop the rest of an overlong line
        } else if (line_.size() >= MAX_LINE) {
            ++stats_.overlong;
            truncating_ = true;
            line_.clear();          // an overlong line is never stored half
        } else {
            line_ += c;
        }
    }
}

void SerialBus::lineComplete() {
    ++stats_.lines;
    const bool nmea = line_[0] == '$' || line_[0] == '!';
    if (nmea) {
        ++stats_.nmeaLines;
        if (sink_) sink_(line_);
    } else {
        ++stats_.otherLines;
    }
    if (capturing_ && capture_.size() < captureMax_) capture_.push_back(line_);
}

Status SerialBus::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    Status s = stats_;
    s.running   = running_;
    s.available = available_;
    s.config    = hasPending_ ? pending_ : config_;
    return s;
}

bool SerialBus::beginCapture(size_t maxLines) {
    std::lock_guard<std::mutex> lk(mu_);
    if (capturing_) return false;
    capturing_ = true;
    captureMax_ = maxLines == 0 || maxLines > CAPTURE_MAX ? CAPTURE_MAX : maxLines;
    capture_.clear();
    return true;
}

std::vector<std::string> SerialBus::endCapture() {
    std::lock_guard<std::mutex> lk(mu_);
    capturing_ = false;
    std::vector<std::string> out;
    out.swap(capture_);
    return out;
}

BusReadResult linesToResult(const std::vector<std::string>& lines, ParseMode mode,
                            uint32_t durationMs) {
    BusReadResult r;
    r.durationMs = durationMs;
    r.linesReceived = lines.size();
    for (const auto& l : lines) {
        if (mode == ParseMode::RAW) r.rawLines.push_back(l);
        else                        r.parsedNMEA.push_back(NMEAParser::parse(l));
    }
    return r;
}

} // namespace serial
} // namespace mcp
