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
    bool laneAnimationActive() const {
        return lanePositionMs_ != (laneTargetVisible_ ? kLaneTransitionMs : 0);
    }
    bool layoutAnimationActive() const {
        return laneAnimationActive() || speedAreaPositionMs_ != (speedAreaTargetWide_ ? kSpeedAreaTransitionMs : 0);
    }
    bool animationActive() const {
        return marqueeActive_ || clockActive_ || overspeedBorderActive_ || layoutAnimationActive();
    }

private:
    static constexpr int kLaneTransitionMs = 300;
    static constexpr int kSpeedAreaTransitionMs = 240;
    bool useExpandedMain() const;
    bool updateLaneAnimation(const HudState &state, bool enabled, bool animate, uint64_t nowMs);
    void renderRegion(const Rect &region, const HudState &state, const DeviceSettings &settings,
                      const SystemStatusSnapshot &systemStatus);
    void renderSystemStatus(Canvas &canvas, const Rect &region,
                            const SystemStatusSnapshot &systemStatus,
                            const DeviceSettings &settings);
    void renderMainIndicators(Canvas &canvas, const Rect &region,
                              const SystemStatusSnapshot &systemStatus, bool cydSpeedArea = false);
    bool updateSpeedAreaAnimation(bool wide, bool animate, uint64_t nowMs);
    void renderCydSpeedArea(const HudState &state, const DeviceSettings &settings,
                            const SystemStatusSnapshot &systemStatus);
    void drawCydSpeedArea(Canvas &canvas, const HudState &state, const DeviceSettings &settings,
                          int progress);
    void renderStatus(Canvas &canvas, const Rect &region, const HudState &state, const DeviceSettings &settings);
    void renderManeuver(Canvas &canvas, const HudState &state, const DeviceSettings &settings);
    void renderSpeed(Canvas &canvas, const HudState &state, const DeviceSettings &settings);
    void renderLimitPrimary(Canvas &canvas, const HudState &state, const DeviceSettings &settings);
    void renderLimits(Canvas &canvas, const HudState &state, const DeviceSettings &settings);
    void renderAlerts(Canvas &canvas, const HudState &state, const DeviceSettings &settings);
    void renderGuidance(Canvas &canvas, const DeviceSettings &settings);
    void renderStreet(Canvas &canvas, const HudState &state,
                      const DeviceSettings &settings);
    void renderV3Sign(Canvas &canvas, const HudState &state);
    void renderV3Speed(Canvas &canvas, const HudState &state, const DeviceSettings &settings);
    void renderV3Alert(Canvas &canvas, const HudState &state, const DeviceSettings &settings,
                       bool primary);
    void renderV3Bar(Canvas &canvas, const HudState &state, const DeviceSettings &settings);
    void renderOverspeedBorder(const HudState &state, const DeviceSettings &settings, bool forceRedraw);
    void drawBorderEdge(const Rect &edge, uint16_t color);

    uint16_t *buffer_{nullptr};
    HudState previous_{};
    DeviceSettings previousSettings_{};
    SystemStatusSnapshot previousSystemStatus_{};
    int64_t renderedClockMinute_{INT64_MIN};
    int8_t renderedClockPhase_{-1};
    uint64_t marqueeEpochMs_{0};
    int marqueeOffset_{0};
    int marqueeRenderedOffset_{-1};
    int marqueeTextWidth_{0};
    int marqueeAvailableWidth_{0};
    bool marqueeActive_{false};
    bool clockActive_{false};
    bool overspeedBorderActive_{false};
    uint64_t speedAreaUpdatedAtMs_{0};
    int speedAreaPositionMs_{0};
    bool speedAreaTargetWide_{false};
    uint64_t laneUpdatedAtMs_{0};
    int lanePositionMs_{0};
    bool laneTargetVisible_{false};
    uint8_t guidanceLaneCount_{0};
    std::array<LaneState, kMaxLanes> guidanceLanes_{};
    decltype(HudState::eta) guidanceEta_{};
    uint8_t previousBorderMask_{0};
    bool anyRegionRenderedThisFrame_{false};
    bool firstFrame_{true};
};

}  // namespace waze_hud
