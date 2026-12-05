#pragma once

#include "config/device_config.h"
#include "display/bitmap_font.h"
#include "display/layout.h"
#include "state/hud_state.h"
#include "system/system_status.h"
#include "esp_err.h"
#include <array>
#include <cstdint>

namespace waze_hud {

class HudRenderer {
public:
    esp_err_t init();
    void render(const HudState &state, const DeviceSettings &settings,
                const SystemStatusSnapshot &systemStatus);
    uint32_t refreshIntervalMs() const;

private:
    enum class ContextKind : uint8_t { Empty, Speed, Maneuver, Alert };

    struct PresetContext {
        ContextKind kind{ContextKind::Empty};
        int speedKmh{0};
        bool overspeed{false};
        Maneuver maneuver{Maneuver::None};
        int roundaboutExit{0};
        int maneuverDistanceM{0};
        std::array<char, kMaxStreetUtf8Bytes + 1> nextStreet{};
        AlertState alert{};
    };

    void renderWaiting(Canvas &canvas, const HudState &state);
    void renderSystemStatus(Canvas &canvas, const SystemStatusSnapshot &systemStatus,
                            const DeviceSettings &settings);
    void renderAlertSide(Canvas &canvas, const AlertState &alert, int centerY);
    void renderManeuverSide(Canvas &canvas, Maneuver maneuver, int exit, int distanceM,
                            const char *nextStreet, int arrowX);
    void renderSpeedSide(Canvas &canvas, int speedKmh, bool overspeed, bool compact);
    void renderPortrait(Canvas &canvas, const HudState &state, const DeviceSettings &settings,
                        bool overspeed, bool borderVisible, int64_t clockMinute);
    void drawPresetContext(Canvas &canvas, const PresetContext &context);
    void renderPresetContext(Canvas &canvas, const PresetContext &context, const DeviceSettings &settings);

    uint16_t *buffer_{nullptr};
    HudState previous_{};
    DeviceSettings previousSettings_{};
    SystemStatusSnapshot previousSystemStatus_{};
    int64_t overspeedSinceUs_{-1};
    int64_t clockMinute_{-1};
    bool overspeedBorderVisible_{false};
    PresetContext currentContext_{};
    PresetContext outgoingContext_{};
    int64_t contextTransitionUs_{-1};
    bool contextReady_{false};
    bool firstFrame_{true};
};

}  // namespace waze_hud
