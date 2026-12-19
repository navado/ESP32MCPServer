#pragma once

// ESP32 TWAI (CAN 2.0B) controller driver for CanBus.  ESP32 builds only:
// the body is compiled out on native / nRF builds.
//
// Alert-driven: waitEvents() blocks in twai_read_alerts() and maps the alerts
// to can::Event bits; frames are drained with receive(..., 0).  All methods
// except send() and driverStatus() must be called from the CanBus service task.

#include "CanBus.h"

#if defined(ESP32) && !defined(NATIVE_TEST)

namespace mcp {

class TwaiCanPort : public can::ICanDriver {
public:
    // stbPin: transceiver standby pin driven LOW while running (-1 = none).
    TwaiCanPort(int txPin, int rxPin, int stbPin = -1)
        : tx_(txPin), rx_(rxPin), stb_(stbPin) {}

    bool start(const can::Config& cfg, can::Mode mode) override;
    void stop() override;
    uint32_t waitEvents(uint32_t timeoutMs) override;
    bool initiateRecovery() override;
    bool restartAfterRecovery() override;
    can::DriverStatus driverStatus() override;

    bool receive(CANFrameRaw& frame, uint32_t timeoutMs) override;
    bool send(const CANFrameRaw& frame) override;

private:
    int  tx_, rx_, stb_;
    volatile bool installed_ = false;
    uint32_t lastLogMs_ = 0;
};

} // namespace mcp

#endif
