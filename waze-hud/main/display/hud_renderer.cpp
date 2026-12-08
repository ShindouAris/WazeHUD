#include "display/hud_renderer.h"

#include "assets/cyd_display_assets.h"
#include "display/colors.h"
#include "display/display_driver.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace waze_hud {
namespace {
constexpr char kTag[] = "DISPLAY";
#if CONFIG_WAZE_HUD_DISPLAY_CYD_28
constexpr bool kCydDisplay = true;
#else
constexpr bool kCydDisplay = false;
#endif
constexpr uint16_t kDivider = colors::rgb565(43, 69, 81);
constexpr uint16_t kRouteCyan = colors::rgb565(100, 220, 244);
constexpr uint16_t kLightInk = colors::rgb565(236, 247, 250);
constexpr uint16_t kSecondaryInk = colors::rgb565(151, 182, 194);
constexpr int kEtaWidth = 65;

uint16_t fadeOnBlack(uint16_t color, int opacity) {
    const int red = ((color >> 11) * opacity + 127) / 255;
    const int green = (((color >> 5) & 63) * opacity + 127) / 255;
    const int blue = ((color & 31) * opacity + 127) / 255;
    return static_cast<uint16_t>((red << 11) | (green << 5) | blue);
}

constexpr int mainY(int value) {
#if CONFIG_WAZE_HUD_DISPLAY_CYD_28
    return value;
#else
    return value * layout::UiYScaleNumerator / layout::UiYScaleDenominator;
#endif
}

constexpr int screenY(int value) {
    return value * layout::UiYScaleNumerator / layout::UiYScaleDenominator;
}

uint16_t foreground(const DeviceSettings &settings) {
    if (settings.theme == UiTheme::Night) return colors::rgb565(220, 105, 80);
    return kCydDisplay ? kLightInk : colors::Foreground;
}

uint16_t routeColor(const DeviceSettings &settings) {
    return settings.theme == UiTheme::Night ? foreground(settings) : kRouteCyan;
}

template <typename Left, typename Right>
bool sameText(const Left &left, const Right &right) { return std::strcmp(left.data(), right.data()) == 0; }

bool maneuverChanged(const HudState &a, const HudState &b) {
    return a.maneuver != b.maneuver || a.secondManeuver != b.secondManeuver ||
           a.maneuverDistanceM != b.maneuverDistanceM ||
           a.roundaboutExit != b.roundaboutExit;
}

bool isRoundaboutManeuver(Maneuver maneuver) {
    return maneuver == Maneuver::Roundabout || maneuver == Maneuver::RoundaboutLeft ||
           maneuver == Maneuver::RoundaboutRight ||
           maneuver == Maneuver::RoundaboutStraight ||
           maneuver == Maneuver::RoundaboutUTurn;
}

bool alertsChanged(const HudState &a, const HudState &b) {
    if (!(a.nearestAlert == b.nearestAlert) || a.upcomingAlertCount != b.upcomingAlertCount ||
        a.noPassingZone != b.noPassingZone || a.noPassingRemainingM != b.noPassingRemainingM) return true;
    for (uint8_t i = 0; i < a.upcomingAlertCount; ++i)
        if (!(a.upcomingAlerts[i] == b.upcomingAlerts[i])) return true;
    return false;
}

bool gapChanged(const HudState &a, const HudState &b) {
    return a.hasGap != b.hasGap || a.gapMeters != b.gapMeters || a.gapTooClose != b.gapTooClose;
}

bool guidanceChanged(const HudState &a, const HudState &b) {
    if (!sameText(a.eta, b.eta) || a.laneCount != b.laneCount || alertsChanged(a, b))
        return true;
    for (uint8_t index = 0; index < a.laneCount; ++index)
        if (!(a.lanes[index] == b.lanes[index])) return true;
    return false;
}

bool hasSettingsChanged(const DeviceSettings &a, const DeviceSettings &b) {
    return a.brightness != b.brightness ||
#if CONFIG_WAZE_HUD_DISPLAY_CYD_28
           a.autoBrightness != b.autoBrightness ||
           a.invertColor != b.invertColor ||
           a.colorBgr != b.colorBgr ||
           a.backlightPin != b.backlightPin ||
           a.overspeedBorder != b.overspeedBorder ||
#endif
           a.theme != b.theme || a.showStreet != b.showStreet ||
           a.speedDisplayMode != b.speedDisplayMode ||
           a.mirrorHud != b.mirrorHud || a.rotateDisplay != b.rotateDisplay ||
           a.overspeedOffsetKmh != b.overspeedOffsetKmh ||
           a.speedOffsetKmh != b.speedOffsetKmh ||
           a.speedOffsetPercent != b.speedOffsetPercent ||
           a.offsetX != b.offsetX || a.offsetY != b.offsetY || a.revision != b.revision;
}

bool firmwareOverspeed(const HudState &state, const DeviceSettings &settings) {
    if (state.speedLimitKmh <= 0) return false;
    const int threshold = std::max(0, state.speedLimitKmh +
                                     static_cast<int>(settings.overspeedOffsetKmh));
    const int effectiveSpeed = adjustedSpeed(state.speedKmh, settings);
    return effectiveSpeed > threshold;
}

uint16_t alertDistanceColor(int distanceM, uint16_t normalColor) {
    return distanceM >= 0 && distanceM < 500
        ? (kCydDisplay ? kRouteCyan : colors::Blue) : normalColor;
}

uint16_t bleSignalColor(const SystemStatusSnapshot &status) {
    if (!status.bleConnected) return colors::Muted;
    if (status.bleRssiDbm >= -60) return colors::Green;
    if (status.bleRssiDbm >= -75) return colors::Blue;
    if (status.bleRssiDbm >= -85) return colors::Amber;
    return colors::Red;
}

int64_t localClockMillis(const HudState &state) {
    if (state.clockUnixSeconds <= 0) return INT64_MIN;
    const uint64_t nowMs = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    const uint64_t elapsedMs = nowMs >= state.clockSyncMonotonicMs
        ? nowMs - state.clockSyncMonotonicMs : 0U;
    return state.clockUnixSeconds * 1000LL + static_cast<int64_t>(elapsedMs) +
           static_cast<int64_t>(state.timezoneOffsetMinutes) * 60000LL;
}

const char *displayStreet(const HudState &state) {
    // Hiển thị tên đường
    if (state.currentStreet[0] != 0) return state.currentStreet.data();
    return "Cầu đường chưa đặt tên";
}

bool sameRegion(const Rect &left, const Rect &right) {
    return left.x == right.x && left.y == right.y && left.width == right.width &&
           left.height == right.height;
}

void arrowHead(Canvas &canvas, int x, int y, int dx, int dy, uint16_t color, int thickness) {
    if (std::abs(dx) >= std::abs(dy)) {
        const int sign = dx >= 0 ? 1 : -1;
        canvas.line(x, y, x - sign * 9, y - 7, color, thickness);
        canvas.line(x, y, x - sign * 9, y + 7, color, thickness);
    } else {
        const int sign = dy >= 0 ? 1 : -1;
        canvas.line(x, y, x - 7, y - sign * 9, color, thickness);
        canvas.line(x, y, x + 7, y - sign * 9, color, thickness);
    }
}

void laneArrowHead(Canvas &canvas, int x, int y, int dx, int dy, uint16_t color) {
    const assets::AlphaMask *head = &assets::kLaneArrowHeadUp;
    if (dy > 0) {
        head = dx < 0 ? &assets::kLaneArrowHeadDownLeft
                      : dx > 0 ? &assets::kLaneArrowHeadDownRight
                               : &assets::kLaneArrowHeadDown;
    } else if (dy < 0) {
        head = dx < 0 ? &assets::kLaneArrowHeadUpLeft
                      : dx > 0 ? &assets::kLaneArrowHeadUpRight
                               : &assets::kLaneArrowHeadUp;
    } else if (dx < 0) {
        head = &assets::kLaneArrowHeadLeft;
    } else if (dx > 0) {
        head = &assets::kLaneArrowHeadRight;
    }
    canvas.alphaMask(x - static_cast<int>(head->width) / 2,
                     y - static_cast<int>(head->height) / 2, *head, color);
}

void drawGuidanceLane(Canvas &canvas, int x, int spacing, const LaneState &lane,
                      uint16_t foregroundColor, uint16_t mutedColor) {
    constexpr int baseline = 40;
    constexpr int junction = 29;
    const bool selectedLane = lane.selectedMask != 0;
    const uint16_t stemColor = selectedLane ? foregroundColor : mutedColor;
    const int stemThickness = selectedLane ? 3 : 2;
    canvas.line(x, baseline, x, junction, stemColor, stemThickness);
    if (selectedLane)
        canvas.fillRect(x - spacing / 2 + 2, 47, std::max(2, spacing - 4), 2,
                        foregroundColor);

    const int branchWidth = std::max(3, std::min(7, spacing / 2 - 2));
    for (int bit = 0; bit < 8; ++bit) {
        const uint8_t flag = static_cast<uint8_t>(1U << bit);
        if ((lane.directionMask & flag) == 0) continue;
        const bool selectedDirection = (lane.selectedMask & flag) != 0;
        const uint16_t color = selectedDirection ? foregroundColor : mutedColor;
        const int thickness = selectedDirection ? 3 : 2;
        int endX = x;
        int endY = 15;
        switch (bit) {
            case 1: endX = x - std::max(2, branchWidth / 2); endY = 16; break;
            case 2: endX = x - branchWidth; endY = 19; break;
            case 3: endX = x - branchWidth; endY = 23; break;
            case 4: endX = x + std::max(2, branchWidth / 2); endY = 16; break;
            case 5: endX = x + branchWidth; endY = 19; break;
            case 6: endX = x + branchWidth; endY = 23; break;
            case 7:
                endX = x - branchWidth;
                canvas.line(x, junction, endX, 22, color, thickness);
                canvas.line(endX, 22, endX, 28, color, thickness);
                laneArrowHead(canvas, endX, 28, 0, 1, color);
                continue;
            default: break;
        }
        canvas.line(x, junction, endX, endY, color, thickness);
        laneArrowHead(canvas, endX, endY, endX - x, endY - junction, color);
    }
}

const assets::AlphaMask *maneuverAsset(Maneuver maneuver) {
    switch (maneuver) {
        case Maneuver::Continue: return &assets::kManeuverContinue;
        case Maneuver::Left: return &assets::kManeuverLeft;
        case Maneuver::Right: return &assets::kManeuverRight;
        case Maneuver::UTurn: return &assets::kManeuverUTurn;
        case Maneuver::Roundabout: return &assets::kManeuverRoundabout;
        case Maneuver::RoundaboutLeft: return &assets::kManeuverRoundaboutLeft;
        case Maneuver::RoundaboutRight: return &assets::kManeuverRoundaboutRight;
        case Maneuver::RoundaboutStraight: return &assets::kManeuverRoundaboutStraight;
        case Maneuver::RoundaboutUTurn: return &assets::kManeuverRoundaboutUTurn;
        case Maneuver::KeepLeft: return &assets::kManeuverExitLeft;
        case Maneuver::KeepRight: return &assets::kManeuverExitRight;
        case Maneuver::ExitLeft: return &assets::kManeuverExitLeft;
        case Maneuver::ExitRight: return &assets::kManeuverExitRight;
        case Maneuver::Arrive: return &assets::kManeuverArrive;
        default: return nullptr;
    }
}

void drawRoundaboutExit(Canvas &canvas, int exit, uint16_t color) {
    if (exit <= 0) return;
    char number[12];
    std::snprintf(number,sizeof(number),"%d",exit);
    constexpr int centerX = 42;
    constexpr int width = 36;
    canvas.fontText(centerX-width/2,mainY(65)-assets::kNumberMedium.lineHeight/2,
                    number,assets::kNumberMedium,color,width,true);
}

enum class SpeedSignContext { Current, AlertLarge, AlertSmall };

const assets::ColorBitmap *speedLimitAsset(int value, SpeedSignContext context) {
    for (std::size_t index = 0; index < assets::kSpeedLimitAssetCount; ++index) {
        const assets::SpeedLimitAssetSet &entry = assets::kSpeedLimitAssets[index];
        if (entry.value != value) continue;
        switch (context) {
            case SpeedSignContext::Current: return entry.current;
            case SpeedSignContext::AlertLarge: return entry.alertLarge;
            case SpeedSignContext::AlertSmall: return entry.alertSmall;
        }
    }
    return nullptr;
}

void drawManeuverIcon(Canvas &canvas, Maneuver maneuver, int exit, uint16_t color) {
    constexpr int cx = 42;
    const int top = mainY(38);
    const int bottom = mainY(92);
    const int thick = 5;
    if (maneuver == Maneuver::None) return;
    if (const assets::AlphaMask *asset = maneuverAsset(maneuver)) {
        canvas.alphaMask(12, mainY(34), *asset, color);
        if (isRoundaboutManeuver(maneuver) && exit > 0) {
            drawRoundaboutExit(canvas,exit,color);
        }
        return;
    }
    if (maneuver == Maneuver::Arrive) {
        canvas.line(cx - 18, top + 7, cx - 18, bottom - 3, color, 3);
        canvas.fillRect(cx - 15, top + 8, 28, 18, color);
        canvas.fillRect(cx - 10, top + 13, 5, 5, colors::Background);
        canvas.fillRect(cx, top + 13, 5, 5, colors::Background);
        return;
    }
    if (isRoundaboutManeuver(maneuver)) {
        canvas.circle(cx, mainY(65), 20, color, 4);
        canvas.line(cx, bottom, cx, mainY(83), color, thick);
        if (maneuver == Maneuver::RoundaboutStraight) {
            canvas.line(cx, mainY(45), cx, top, color, thick);
            arrowHead(canvas, cx, top, 0, -1, color, 3);
            drawRoundaboutExit(canvas,exit,color);
            return;
        }
        if (maneuver == Maneuver::RoundaboutUTurn) {
            const int endX = cx - 27;
            canvas.line(cx - 19, mainY(65), endX, mainY(65), color, thick);
            canvas.line(endX, mainY(65), endX, mainY(78), color, thick);
            arrowHead(canvas, endX, mainY(78), 0, 1, color, 3);
            drawRoundaboutExit(canvas,exit,color);
            return;
        }
        const bool left = maneuver == Maneuver::RoundaboutLeft;
        const int endX = left ? cx - 27 : cx + 27;
        canvas.line(left ? cx - 19 : cx + 19, mainY(65), endX, mainY(65), color, thick);
        arrowHead(canvas, endX, mainY(65), left ? -1 : 1, 0, color, 3);
        drawRoundaboutExit(canvas,exit,color);
        return;
    }
    if (maneuver == Maneuver::UTurn || maneuver == Maneuver::UTurnRightReserved) {
        const bool right = maneuver == Maneuver::UTurnRightReserved;
        const int side = right ? 1 : -1;
        canvas.line(cx, bottom, cx, mainY(55), color, thick);
        canvas.line(cx, mainY(55), cx + side * 16, mainY(43), color, thick);
        canvas.line(cx + side * 16, mainY(43), cx + side * 27, mainY(55), color, thick);
        canvas.line(cx + side * 27, mainY(55), cx + side * 27, mainY(68), color, thick);
        arrowHead(canvas, cx + side * 27, mainY(68), 0, 1, color, 3);
        return;
    }

    int endX = cx, endY = top;
    switch (maneuver) {
        case Maneuver::Left: endX = 15; endY = mainY(53); break;
        case Maneuver::Right: endX = 69; endY = mainY(53); break;
        case Maneuver::SlightLeft: case Maneuver::KeepLeft: endX = 21; endY = mainY(42); break;
        case Maneuver::SlightRight: case Maneuver::KeepRight: endX = 63; endY = mainY(42); break;
        case Maneuver::SharpLeft: case Maneuver::ExitLeft: endX = 14; endY = mainY(73); break;
        case Maneuver::SharpRight: case Maneuver::ExitRight: endX = 70; endY = mainY(73); break;
        default: break;
    }
    canvas.line(cx, bottom, cx, mainY(69), color, thick);
    canvas.line(cx, mainY(69), endX, endY, color, thick);
    arrowHead(canvas, endX, endY, endX - cx, endY - mainY(69), color, 3);
}

const assets::ColorBitmap *alertAsset(AlertKind kind, bool dominant) {
    const uint8_t code = static_cast<uint8_t>(kind);
    for (std::size_t index = 0; index < assets::kAlertAssetCount; ++index) {
        const assets::AlertAssetSet &entry = assets::kAlertAssets[index];
        if (entry.code == code) return dominant ? entry.large : entry.small;
    }
    return nullptr;
}

uint16_t trafficSeverityColor(uint8_t severity) {
    switch (severity) {
        case 1: return colors::Green;
        case 2: return colors::Amber;
        case 3: return colors::rgb565(255, 112, 24);
        case 4: case 5: return colors::Red;
        default: return colors::Muted;
    }
}

const assets::ColorBitmap *trafficJamAsset(uint8_t severity, bool dominant) {
    switch (severity) {
        case 1: return dominant ? &assets::kAlertTrafficJam1Large
                                : &assets::kAlertTrafficJam1Small;
        case 2: return dominant ? &assets::kAlertTrafficJam2Large
                                : &assets::kAlertTrafficJam2Small;
        case 4: case 5: return dominant ? &assets::kAlertTrafficJam4Large
                                        : &assets::kAlertTrafficJam4Small;
        default: return alertAsset(AlertKind::TrafficJam, dominant);
    }
}

const char *trafficSeverityLabel(uint8_t severity) {
    switch (severity) {
        case 1: return "NHẸ";
        case 2: return "VỪA";
        case 3: return "NẶNG";
        case 4: return "ĐỨNG IM";
        case 5: return "ĐƯỜNG ĐÓNG";
        default: return "KẸT XE";
    }
}

void drawTrafficSeverityTicks(Canvas &canvas, int centerX, int y,
                              uint8_t severity, uint16_t color) {
    if (severity == 0) return;
    constexpr int tickWidth = 4;
    constexpr int gap = 2;
    constexpr int totalWidth = 5 * tickWidth + 4 * gap;
    const int startX = centerX - totalWidth / 2;
    for (int tick = 0; tick < 5; ++tick)
        canvas.fillRect(startX + tick * (tickWidth + gap), y, tickWidth, 3,
                        tick < severity ? color : colors::Muted);
}

void drawCydSpeedSign(Canvas &canvas, int centerX, int centerY, int limit,
                      const assets::ColorBitmap &sign, const assets::BitmapFont &font,
                      uint16_t ink = colors::Black) {
    canvas.colorBitmap(centerX - sign.width / 2, centerY - sign.height / 2, sign);
    char value[4] = "?";
    if (limit > 0 && limit <= 999)
        std::snprintf(value, sizeof(value), "%d", limit);
    const int width = sign.width * 2 / 3;
    canvas.fontText(centerX - width / 2, centerY - font.lineHeight / 2, value,
                    font, ink, width, true);
}

void drawScaledNumber(Canvas &canvas, int x, int y, int width, int scale,
                      const char *value, uint16_t color) {
    const auto &font = assets::kNumberLarge;
    const int textWidth = canvas.fontTextWidth(value, font);
    if (textWidth != 0) scale = std::min(scale, (width - 2) * 100 / textWidth);
    const int textHeight = (font.lineHeight * scale + 50) / 100;
    canvas.fontText(x - width / 2, y - textHeight / 2, value, font, color, width, true, scale);
}

void drawScaledSpeedSign(Canvas &canvas, int x, int y, int diameter, int limit,
                         const assets::ColorBitmap &art, uint16_t ink) {
    canvas.scaledColorBitmap(x - diameter / 2, y - diameter / 2, diameter, art);
    char value[5] = "?";
    if (limit > 0 && limit <= 999) std::snprintf(value, sizeof(value), "%d", limit);
    drawScaledNumber(canvas, x, y, diameter * 2 / 3, diameter * 9 / 10, value, ink);
}

void drawAlertIcon(Canvas &canvas, int cx, int cy, int radius, const AlertState &alert, bool dominant) {
    if (alert.kind == AlertKind::None) return;
    if (alert.kind == AlertKind::SpeedDrop) {
        const assets::ColorBitmap *sign = speedLimitAsset(
            alert.valueKmh, dominant ? SpeedSignContext::AlertLarge : SpeedSignContext::AlertSmall);
        if (sign && sign->pixels && sign->alpha) {
            canvas.colorBitmap(cx - sign->width / 2, cy - sign->height / 2, *sign);
            return;
        }
        const int thick = dominant ? 3 : 2;
        char value[5]{};
        canvas.fillCircle(cx,cy,radius,colors::White);
        canvas.circle(cx,cy,radius,colors::Red,thick);
        std::snprintf(value,sizeof(value),"%d",alert.valueKmh);
        if (dominant)
            canvas.fontText(cx-radius,cy-assets::kNumberMedium.lineHeight/2,value,
                            assets::kNumberMedium,colors::Black,2*radius,true);
        else
            canvas.fontText(cx-radius,cy-assets::kNumberSmall.lineHeight/2,value,
                            assets::kNumberSmall,colors::Black,2*radius,true);
        return;
    }

    const bool trafficJam = alert.kind == AlertKind::TrafficJam;
    const uint16_t severityColor = trafficSeverityColor(alert.trafficSeverity);
    if (trafficJam && alert.trafficSeverity > 0)
        canvas.circle(cx, cy, radius + (dominant ? 3 : 2), severityColor,
                      dominant ? 2 : 1);
    const assets::ColorBitmap *bitmap = trafficJam
        ? trafficJamAsset(alert.trafficSeverity, dominant) : alertAsset(alert.kind, dominant);
    if (!bitmap) bitmap = alertAsset(AlertKind::Hazard, dominant);
    if (bitmap && bitmap->pixels && bitmap->alpha) {
        canvas.colorBitmap(cx - bitmap->width / 2, cy - bitmap->height / 2, *bitmap);
        if (trafficJam && !dominant)
            drawTrafficSeverityTicks(canvas, cx, cy + radius + 3,
                                     alert.trafficSeverity, severityColor);
        return;
    }

    // Last-resort primitive only when the generated hazard asset is absent.
    canvas.triangle(cx,cy-radius,cx-radius,cy+radius,cx+radius,cy+radius,colors::Amber);
    canvas.fontText(cx-radius,cy-assets::kTextMedium.lineHeight/2,"!",assets::kTextMedium,
                    colors::Amber,2*radius,true);
}

// Dominant alert: an active no-passing zone overrides the nearest alert.
AlertState primaryAlert(const HudState &state) {
    AlertState primary = state.nearestAlert;
    if (state.noPassingZone) {
        primary.kind = AlertKind::NoPassing;
        primary.distanceM = state.noPassingRemainingM;
        primary.valueKmh = 0;
    }
    return primary;
}

bool hasRightPanelContent(const HudState &state) {
    if (state.hasGap || primaryAlert(state).kind != AlertKind::None) return true;
    const int count = std::min<int>(state.upcomingAlertCount, 2);
    return std::any_of(state.upcomingAlerts.begin(), state.upcomingAlerts.begin() + count,
                       [](const AlertState &alert) { return alert.kind != AlertKind::None; });
}

int easedProgress(int position, int duration) {
    constexpr int full = 255;
    constexpr int scale = full * full;
    const int progress = position * full / duration;
    return (progress * progress * (3 * full - 2 * progress) + scale / 2) / scale;
}

// First alert that is not already shown as the primary alert.
AlertState secondaryAlert(const HudState &state) {
    if (!state.noPassingZone)
        return state.upcomingAlertCount > 0 ? state.upcomingAlerts[0] : AlertState{};
    AlertState upcoming = state.nearestAlert;
    if (upcoming.kind == AlertKind::NoPassing) upcoming = {};
    for (uint8_t index = 0; upcoming.kind == AlertKind::None &&
                            index < state.upcomingAlertCount; ++index) {
        if (state.upcomingAlerts[index].kind != AlertKind::NoPassing)
            upcoming = state.upcomingAlerts[index];
    }
    return upcoming == primaryAlert(state) ? AlertState{} : upcoming;
}

void drawRegionDividers(Canvas &canvas, const Rect &region) {
    if (kCydDisplay) return;
    if (region.x + region.width < layout::Width)
        canvas.fillRect(region.width - 1, 0, 1, region.height, colors::Muted);
    if (region.y + region.height < layout::Height)
        canvas.fillRect(0, region.height - 1, region.width, 1, colors::Muted);
}

void formatDistance(int meters, char *output, size_t capacity) {
    if (meters < 0) { output[0] = 0; return; }
    if (meters < 1000) std::snprintf(output, capacity, "%d M", meters);
    else if (meters < 10000) std::snprintf(output, capacity, "%.1f KM", meters / 1000.0);
    else std::snprintf(output, capacity, "%d KM", meters / 1000 + (meters % 1000 >= 500));
}
}  // namespace

esp_err_t HudRenderer::init() {
    buffer_ = static_cast<uint16_t *>(heap_caps_malloc(layout::MaxRegionPixels * sizeof(uint16_t),
                                                       MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!buffer_) {
        ESP_LOGE(kTag, "Unable to allocate %d-byte dirty-region buffer",
                 layout::MaxRegionPixels * static_cast<int>(sizeof(uint16_t)));
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool HudRenderer::useExpandedMain() const {
    return kCydDisplay && !laneTargetVisible_ && lanePositionMs_ == 0;
}

bool HudRenderer::updateLaneAnimation(const HudState &state, bool enabled, bool animate, uint64_t nowMs) {
    const bool targetVisible = enabled && state.laneCount != 0;
    const int previousPosition = lanePositionMs_;
    if (animate) {
        const int elapsed = static_cast<int>(std::min<uint64_t>(nowMs - laneUpdatedAtMs_, kLaneTransitionMs));
        const int delta = laneTargetVisible_ ? elapsed : -elapsed;
        lanePositionMs_ = std::clamp(lanePositionMs_ + delta, 0, kLaneTransitionMs);
    } else {
        lanePositionMs_ = targetVisible ? kLaneTransitionMs : 0;
    }
    laneUpdatedAtMs_ = nowMs;
    laneTargetVisible_ = targetVisible;
    if (targetVisible) {
        guidanceLanes_ = state.lanes;
        guidanceLaneCount_ = std::min<uint8_t>(state.laneCount, guidanceLanes_.size());
        guidanceEta_ = state.eta;
    }
    return lanePositionMs_ != previousPosition;
}

bool HudRenderer::updateSpeedAreaAnimation(bool wide, bool animate, uint64_t nowMs) {
    const int previousPosition = speedAreaPositionMs_;
    if (animate) {
        const int elapsed = static_cast<int>(std::min<uint64_t>(nowMs - speedAreaUpdatedAtMs_, kSpeedAreaTransitionMs));
        const int delta = speedAreaTargetWide_ ? elapsed : -elapsed;
        speedAreaPositionMs_ = std::clamp(speedAreaPositionMs_ + delta, 0, kSpeedAreaTransitionMs);
    } else {
        speedAreaPositionMs_ = wide ? kSpeedAreaTransitionMs : 0;
    }
    speedAreaUpdatedAtMs_ = nowMs;
    speedAreaTargetWide_ = wide;
    return speedAreaPositionMs_ != previousPosition;
}

void HudRenderer::render(const HudState &state, const DeviceSettings &settings,
                         const SystemStatusSnapshot &systemStatus) {
    anyRegionRenderedThisFrame_ = false;
    const int64_t currentClockMillis = localClockMillis(state);
    const int64_t currentClockSecond = currentClockMillis == INT64_MIN
        ? INT64_MIN : currentClockMillis / 1000LL;
    const int64_t currentClockMinute = currentClockSecond == INT64_MIN
        ? INT64_MIN : currentClockSecond / 60;
    const int8_t currentClockPhase = currentClockMillis == INT64_MIN
        ? -1 : static_cast<int8_t>((currentClockMillis % 1000LL) < 500LL);
    clockActive_ = state.connected && state.hasProducerState && currentClockSecond != INT64_MIN;
    const bool streetChanged = firstFrame_ || !sameText(state.currentStreet, previous_.currentStreet);
    const bool noNavigation = settings.speedDisplayMode == SpeedDisplayMode::NoNavigation;
    const bool guidanceEnabled = kCydDisplay && !noNavigation && !systemStatus.visible &&
                              state.connected && state.hasProducerState;
    const bool animateGuidance = guidanceEnabled && !firstFrame_ && !previousSystemStatus_.visible &&
                                 previous_.connected && previous_.hasProducerState &&
                                 previousSettings_.speedDisplayMode != SpeedDisplayMode::NoNavigation;
    const uint64_t nowMs = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    const bool wasExpanded = useExpandedMain();
    const bool guidanceFrameChanged = updateLaneAnimation(state, guidanceEnabled, animateGuidance, nowMs);
    const bool animateSpeedArea = animateGuidance &&
                                  settings.speedDisplayMode == previousSettings_.speedDisplayMode;
    const bool speedAreaChanged = updateSpeedAreaAnimation(
        guidanceEnabled && !hasRightPanelContent(state), animateSpeedArea, nowMs);
    const bool expandedMain = !noNavigation && useExpandedMain();
    const bool mainLayoutChanged = guidanceEnabled && wasExpanded != expandedMain;
    const int streetInset = expandedMain && state.eta[0] != 0 ? kEtaWidth : 0;
    const int availableStreetWidth = noNavigation ? layout::V3Street.width - 10
        : (currentClockMinute != INT64_MIN ? 248 : 310) - streetInset;
    Canvas metrics(buffer_, layout::Street.width, layout::Street.height);
    const int streetWidth = settings.showStreet
        ? metrics.fontTextWidth(displayStreet(state), assets::kTextMedium) : 0;
    const bool shouldMarquee = state.connected && state.hasProducerState && settings.showStreet &&
                               streetWidth > availableStreetWidth;
    if (!shouldMarquee) {
        marqueeActive_ = false;
        marqueeOffset_ = 0;
    } else {
        if (!marqueeActive_ || streetChanged || streetWidth != marqueeTextWidth_ ||
            availableStreetWidth != marqueeAvailableWidth_) {
            marqueeEpochMs_ = nowMs;
            marqueeOffset_ = 0;
            marqueeRenderedOffset_ = -1;
        }
        marqueeActive_ = true;
        marqueeTextWidth_ = streetWidth;
        marqueeAvailableWidth_ = availableStreetWidth;
        constexpr uint64_t kStartHoldMs = 1200;
        constexpr uint64_t kEndHoldMs = 900;
        constexpr uint64_t kMsPerPixel = 45;
        const int overflow = streetWidth - availableStreetWidth;
        const uint64_t scrollMs = static_cast<uint64_t>(overflow) * kMsPerPixel;
        const uint64_t cycleMs = kStartHoldMs + scrollMs + kEndHoldMs;
        const uint64_t elapsed = cycleMs > 0 ? (nowMs - marqueeEpochMs_) % cycleMs : 0;
        if (elapsed < kStartHoldMs) marqueeOffset_ = 0;
        else if (elapsed < kStartHoldMs + scrollMs)
            marqueeOffset_ = std::min(overflow, static_cast<int>((elapsed - kStartHoldMs) / kMsPerPixel));
        else marqueeOffset_ = overflow;
    }
    const bool marqueeFrameChanged = marqueeActive_ && marqueeOffset_ != marqueeRenderedOffset_;
    const bool statusChanged = firstFrame_ || state.connected != previous_.connected ||
                               state.hasProducerState != previous_.hasProducerState ||
                               state.navigationActive != previous_.navigationActive;
    const bool configChanged = firstFrame_ || hasSettingsChanged(settings, previousSettings_);
    if (configChanged) {
        const esp_err_t brightnessResult = DisplayDriver::instance().setBrightness(settings.brightness);
        if (brightnessResult != ESP_OK)
            ESP_LOGE(kTag, "Brightness update failed: %s", esp_err_to_name(brightnessResult));
        const esp_err_t orientationResult = DisplayDriver::instance().setOrientation(
            settings.mirrorHud, settings.rotateDisplay);
        if (orientationResult != ESP_OK)
            ESP_LOGE(kTag, "HUD orientation update failed: %s", esp_err_to_name(orientationResult));
#if CONFIG_WAZE_HUD_DISPLAY_CYD_28
        DisplayDriver::instance().setInvertColor(settings.invertColor);
        DisplayDriver::instance().setColorBgr(settings.colorBgr);
        DisplayDriver::instance().setBacklightPin(settings.backlightPin);
#endif
    }
    const bool systemStatusChanged = firstFrame_ || systemStatus != previousSystemStatus_;
    const bool limitPrimary = settings.speedDisplayMode == SpeedDisplayMode::LimitPrimary;
    auto renderSpeedArea = [&]() {
        if (guidanceEnabled) {
            renderCydSpeedArea(state, settings, systemStatus);
        } else if (limitPrimary) {
            renderRegion(layout::SpeedCluster,state,settings,systemStatus);
        } else {
            renderRegion(layout::Speed,state,settings,systemStatus);
            renderRegion(layout::Limits,state,settings,systemStatus);
        }
    };
    auto renderAll = [&]() {
        if (noNavigation) {
            for (const Rect &region : {layout::V3Sign, layout::V3Speed, layout::V3Alert,
                                       layout::V3NextAlert, layout::V3Street, layout::V3Bar})
                renderRegion(region,state,settings,systemStatus);
            return;
        }
        renderRegion(layout::Maneuver,state,settings,systemStatus);
        renderSpeedArea();
        if (!guidanceEnabled) renderRegion(layout::Alerts,state,settings,systemStatus);
        if (!expandedMain || systemStatus.visible || !state.connected || !state.hasProducerState)
            renderRegion(layout::Guidance,state,settings,systemStatus);
        renderRegion(layout::Street,state,settings,systemStatus);
    };
    if (systemStatus.visible) {
        if (systemStatusChanged || configChanged) renderAll();
        previous_ = state;
        previousSettings_ = settings;
        previousSystemStatus_ = systemStatus;
        renderOverspeedBorder(state, settings, anyRegionRenderedThisFrame_);
        firstFrame_ = false;
        return;
    }
    const bool systemStatusClosed = previousSystemStatus_.visible;
    bool streetRendered = false;
    if (systemStatusClosed || statusChanged || configChanged || mainLayoutChanged ||
        !state.connected || !state.hasProducerState) {
        renderAll();
        streetRendered = true;
    } else if (noNavigation) {
        const int currSpeed = adjustedSpeed(state.speedKmh, settings);
        const int prevSpeed = adjustedSpeed(previous_.speedKmh, previousSettings_);
        const bool speedChanged = currSpeed != prevSpeed ||
                                  state.speedLimitKmh != previous_.speedLimitKmh;
        const bool limitChanged = state.speedLimitKmh != previous_.speedLimitKmh ||
                                  state.hasMinimumSpeed != previous_.hasMinimumSpeed ||
                                  state.minimumSpeedKmh != previous_.minimumSpeedKmh;
        if (limitChanged) renderRegion(layout::V3Sign,state,settings,systemStatus);
        if (speedChanged) {
            renderRegion(layout::V3Speed,state,settings,systemStatus);
            renderRegion(layout::V3Bar,state,settings,systemStatus);
        }
        if (alertsChanged(state, previous_)) {
            renderRegion(layout::V3Alert,state,settings,systemStatus);
            renderRegion(layout::V3NextAlert,state,settings,systemStatus);
        } else {
            if (systemStatusChanged) renderRegion(layout::V3Alert,state,settings,systemStatus);
            if (gapChanged(state, previous_))
                renderRegion(layout::V3NextAlert,state,settings,systemStatus);
        }
        if (streetChanged || settings.showStreet != previousSettings_.showStreet ||
            marqueeFrameChanged) {
            renderRegion(layout::V3Street,state,settings,systemStatus);
            streetRendered = true;
        }
    } else {
        if (maneuverChanged(state, previous_)) renderRegion(layout::Maneuver,state,settings,systemStatus);
        const int currSpeed = adjustedSpeed(state.speedKmh, settings);
        const int prevSpeed = adjustedSpeed(previous_.speedKmh, previousSettings_);
        const bool speedChanged = currSpeed != prevSpeed ||
                                  state.speedLimitKmh != previous_.speedLimitKmh;
        const bool limitChanged = state.speedLimitKmh != previous_.speedLimitKmh ||
                                  state.hasMinimumSpeed != previous_.hasMinimumSpeed ||
                                  state.minimumSpeedKmh != previous_.minimumSpeedKmh;
        const bool changedAlerts = alertsChanged(state, previous_) || gapChanged(state, previous_);
        if (guidanceEnabled) {
            if (speedChanged || limitChanged || changedAlerts || speedAreaChanged || systemStatusChanged)
                renderSpeedArea();
        } else {
            if (limitPrimary) {
                if (speedChanged || limitChanged)
                    renderRegion(layout::SpeedCluster,state,settings,systemStatus);
            } else {
                if (speedChanged) renderRegion(layout::Speed,state,settings,systemStatus);
                if (limitChanged) renderRegion(layout::Limits,state,settings,systemStatus);
            }
            if (changedAlerts) renderRegion(layout::Alerts,state,settings,systemStatus);
        }
        const bool streetNeedsRedraw = streetChanged ||
            (expandedMain && !sameText(state.eta, previous_.eta)) ||
            settings.showStreet != previousSettings_.showStreet ||
            currentClockMinute != renderedClockMinute_ ||
            currentClockPhase != renderedClockPhase_ || marqueeFrameChanged;
        if (!expandedMain && (guidanceFrameChanged || guidanceChanged(state, previous_)))
            renderRegion(layout::Guidance,state,settings,systemStatus);
        if (streetNeedsRedraw) {
            renderRegion(layout::Street,state,settings,systemStatus);
            streetRendered = true;
        }
        if (!guidanceEnabled && systemStatusChanged) {
            renderSpeedArea();
            renderRegion(layout::Alerts,state,settings,systemStatus);
        }
    }
    previous_ = state;
    previousSettings_ = settings;
    previousSystemStatus_ = systemStatus;
    renderedClockMinute_ = currentClockMinute;
    renderedClockPhase_ = currentClockPhase;
    if (streetRendered) marqueeRenderedOffset_ = marqueeOffset_;
    renderOverspeedBorder(state, settings, anyRegionRenderedThisFrame_);
    firstFrame_ = false;
}

void HudRenderer::renderRegion(const Rect &region, const HudState &state,
                               const DeviceSettings &settings,
                               const SystemStatusSnapshot &systemStatus) {
    if (region.height == 0) return;
    anyRegionRenderedThisFrame_ = true;
    const bool activeHud = !systemStatus.visible && state.connected && state.hasProducerState;
    const bool noNavigation = settings.speedDisplayMode == SpeedDisplayMode::NoNavigation;
    const bool extendRegion = activeHud && !noNavigation && useExpandedMain() &&
                              region.y == 0 && region.height == layout::MainHeight;

    auto renderTile = [&](const Rect &tile) {
        const Rect physicalRegion = layout::physicalRect(tile);
        Canvas canvas(buffer_, physicalRegion.width, physicalRegion.height, tile.width, tile.height);
        canvas.setTranslation(settings.offsetX, settings.offsetY + region.y - tile.y);
        if (systemStatus.visible) renderSystemStatus(canvas, region, systemStatus, settings);
        else if (!activeHud) renderStatus(canvas, region, state, settings);
        else if (sameRegion(region, layout::Maneuver)) renderManeuver(canvas,state,settings);
        else if (sameRegion(region, layout::SpeedCluster)) renderLimitPrimary(canvas,state,settings);
        else if (sameRegion(region, layout::Speed)) renderSpeed(canvas,state,settings);
        else if (sameRegion(region, layout::Limits)) renderLimits(canvas,state,settings);
        else if (sameRegion(region, layout::Alerts)) renderAlerts(canvas,state,settings);
        else if (sameRegion(region, layout::Guidance)) renderGuidance(canvas,settings);
        else if (sameRegion(region, layout::V3Sign)) renderV3Sign(canvas,state);
        else if (sameRegion(region, layout::V3Speed)) renderV3Speed(canvas,state,settings);
        else if (sameRegion(region, layout::V3Alert)) renderV3Alert(canvas,state,settings,true);
        else if (sameRegion(region, layout::V3NextAlert)) renderV3Alert(canvas,state,settings,false);
        else if (sameRegion(region, layout::V3Bar)) renderV3Bar(canvas,state,settings);
        else renderStreet(canvas,state,settings);
        if (activeHud && noNavigation) drawRegionDividers(canvas, region);
        if (activeHud) renderMainIndicators(canvas, region, systemStatus);
        const esp_err_t result = DisplayDriver::instance().drawRegion(physicalRegion, buffer_);
        if (result != ESP_OK)
            ESP_LOGE(kTag, "Dirty region (%d,%d %dx%d) failed: %s",
                     tile.x, tile.y, tile.width, tile.height, esp_err_to_name(result));
    };

    Rect extended = region;
    if (extendRegion) extended.height += layout::GuidanceHeight;
    if (layout::regionPixels(extended) <= layout::MaxRegionPixels) {
        renderTile(extended);
    } else {
        // The expanded limit-primary column uses two tiles to keep the DMA buffer size fixed.
        renderTile(region);
        renderTile({region.x, layout::MainHeight, region.width, layout::GuidanceHeight});
    }
}

void HudRenderer::renderCydSpeedArea(const HudState &state, const DeviceSettings &settings,
                                     const SystemStatusSnapshot &systemStatus) {
    const int progress = easedProgress(speedAreaPositionMs_, kSpeedAreaTransitionMs);
    const int boundary = layout::Alerts.x + (layout::Alerts.width * progress + 127) / 255;
    const int height = layout::MainHeight + (useExpandedMain() ? layout::GuidanceHeight : 0);
    const auto paintColumn = [&](int left, int width, bool alerts) {
        if (width <= 0) return;
        const int rowsPerTile = layout::MaxRegionPixels / width;
        const Rect column{static_cast<int16_t>(left), 0, static_cast<int16_t>(width), static_cast<int16_t>(height)};
        for (int top = 0; top < height; top += rowsPerTile) {
            const int rows = std::min(rowsPerTile, height - top);
            const Rect tile{column.x, static_cast<int16_t>(top), column.width, static_cast<int16_t>(rows)};
            Canvas canvas(buffer_, width, rows);
            canvas.setTranslation(settings.offsetX, settings.offsetY - top);
            if (alerts)
                renderAlerts(canvas, state, settings);
            else
                drawCydSpeedArea(canvas, state, settings, progress);
            renderMainIndicators(canvas, column, systemStatus, true);
            const esp_err_t result = DisplayDriver::instance().drawRegion(tile, buffer_);
            if (result != ESP_OK)
                ESP_LOGE(kTag, "Speed area (%d,%d %dx%d) failed: %s",
                         tile.x, tile.y, tile.width, tile.height, esp_err_to_name(result));
        }
    };
    anyRegionRenderedThisFrame_ = true;
    paintColumn(layout::Speed.x, boundary - layout::Speed.x, false);
    paintColumn(boundary, layout::Width - boundary, true);
}

void HudRenderer::drawCydSpeedArea(Canvas &canvas, const HudState &state, const DeviceSettings &settings,
                                   int progress) {
    canvas.clear(colors::Panel);
    const bool expanded = useExpandedMain();
    const bool limitPrimary = settings.speedDisplayMode == SpeedDisplayMode::LimitPrimary;
    const bool haveLimit = state.speedLimitKmh > 0;
    const bool haveMinimum = state.hasMinimumSpeed;
    const auto mix = [progress](int compact, int wide) {
        return (compact * (255 - progress) + wide * progress + 127) / 255;
    };

    const int limitX = limitPrimary ? mix(60, 76) : mix(110, haveMinimum ? 131 : 161);
    const int limitY = limitPrimary ? mix(expanded ? 67 : 57, expanded ? 88 : 71)
                                   : mix(expanded ? 70 : haveMinimum ? 58 : 66, expanded ? 74 : 58);
    const int limitSize = limitPrimary ? mix(110, expanded ? 148 : 134) : mix(60, 86);
    if (haveLimit) {
        const auto &art = limitSize == 60 ? assets::kCydCurrentLimitCompact
            : limitSize == 110 ? assets::kCydCurrentLimitPrimary : assets::kCydCurrentLimitWide;
        drawScaledSpeedSign(canvas, limitX, limitY, limitSize, state.speedLimitKmh, art, colors::Black);
    } else if (assets::kNoSpeedCurrent.pixels && assets::kNoSpeedCurrent.alpha) {
        const int size = mix(assets::kNoSpeedCurrent.width, limitPrimary ? 96 : 72);
        canvas.scaledColorBitmap(limitX - size / 2, limitY - size / 2, size, assets::kNoSpeedCurrent);
    }
    if (haveMinimum) {
        const int minimumX = limitPrimary ? mix(expanded ? 60 : 112, 185) : mix(110, 201);
        const int minimumY = limitPrimary ? mix(expanded ? 156 : 119, expanded ? 139 : 82)
                                         : mix(expanded ? 145 : 119, expanded ? 120 : 105);
        const int minimumSize = mix(46, limitPrimary && expanded ? 66 : 62);
        const auto &art = minimumSize == 46 ? assets::kCydMinimumLimitCompact : assets::kCydMinimumLimitWide;
        drawScaledSpeedSign(canvas, minimumX, minimumY, minimumSize, state.minimumSpeedKmh, art, colors::White);
    }

    char speed[5];
    std::snprintf(speed, sizeof(speed), "%d", std::clamp(adjustedSpeed(state.speedKmh, settings), 0, 999));
    const uint16_t speedColor = firmwareOverspeed(state, settings) ? colors::Red : foreground(settings);
    if (limitPrimary) {
        const int compactX = !expanded && haveMinimum ? 36 : 117;
        const int compactY = expanded ? 157 : haveMinimum ? 127 : 110;
        const int wideY = haveMinimum ? (expanded ? 65 : 130) : (expanded ? 91 : 73);
        const int wideScale = !expanded && haveMinimum ? 65 : 75;
        drawScaledNumber(canvas, mix(compactX, 185), mix(compactY, wideY), mix(42, 76), mix(43, wideScale),
                         speed, speedColor);
    } else {
        const bool noSigns = !haveLimit && !haveMinimum;
        const int speedX = mix(40, noSigns ? 65 : 46);
        const int speedY = mix(expanded ? 89 : 65, expanded ? 92 : 70);
        const int width = mix(76, noSigns ? 108 : 84);
        const int scale = mix(expanded ? 125 : 100, noSigns ? 156 : 130);
        drawScaledNumber(canvas, speedX, speedY, width, scale, speed, speedColor);
        canvas.fontText(speedX - width / 2, mix(expanded ? 125 : 99, expanded ? 133 : 107), "km/h",
                        expanded ? assets::kTextMedium : assets::kTextSmall, colors::Muted, width, true);
    }
}

void HudRenderer::renderMainIndicators(Canvas &canvas, const Rect &region,
                                       const SystemStatusSnapshot &systemStatus, bool cydSpeedArea) {
    // Battery is centered across the upper HUD. It is omitted entirely when
    // GPIO4 does not contain a plausible single-cell LiPo voltage.
    if (systemStatus.batteryPresent &&
        (sameRegion(region, layout::Speed) || sameRegion(region, layout::Limits) ||
         (cydSpeedArea && region.x == layout::Speed.x))) {
        constexpr int batteryX = 134;
        const int batteryY = mainY(5);
        constexpr int batteryWidth = 20;
        constexpr int batteryHeight = 11;
        const uint16_t batteryColor = systemStatus.batteryPercent <= 15 ? colors::Red
            : systemStatus.batteryPercent <= 35 ? colors::Amber : colors::Green;
        canvas.fillRect(batteryX - region.x, batteryY - region.y,
                        batteryWidth, batteryHeight, batteryColor);
        canvas.fillRect(batteryX + 2 - region.x, batteryY + 2 - region.y,
                        batteryWidth - 4, batteryHeight - 4, colors::Background);
        canvas.fillRect(batteryX + batteryWidth - region.x, batteryY + 3 - region.y,
                        3, batteryHeight - 6, batteryColor);
        const int fillWidth = (batteryWidth - 6) * systemStatus.batteryPercent / 100;
        canvas.fillRect(batteryX + 3 - region.x, batteryY + 3 - region.y,
                        fillWidth, batteryHeight - 6, batteryColor);
        char percent[8];
        std::snprintf(percent, sizeof(percent), "%u%%",
                      static_cast<unsigned>(systemStatus.batteryPercent));
        canvas.fontText(160 - region.x, mainY(0) - region.y, percent, assets::kTextSmall,
                        batteryColor, 38, false);
    }

    if (cydSpeedArea || sameRegion(region, layout::Alerts) || sameRegion(region, layout::V3Alert)) {
        // Compact Bluetooth rune and four RSSI bars in the upper-right corner.
        constexpr int bluetoothX = 303;
        const int top = mainY(2);
        const int bottom = mainY(14);
        const uint16_t color = bleSignalColor(systemStatus);
        canvas.line(bluetoothX - region.x, top - region.y,
                    bluetoothX - region.x, bottom - region.y, color, 1);
        canvas.line(bluetoothX - region.x, top - region.y,
                    bluetoothX + 4 - region.x, mainY(6) - region.y, color, 1);
        canvas.line(bluetoothX + 4 - region.x, mainY(6) - region.y,
                    bluetoothX - 3 - region.x, mainY(12) - region.y, color, 1);
        canvas.line(bluetoothX - 3 - region.x, mainY(5) - region.y,
                    bluetoothX + 4 - region.x, mainY(11) - region.y, color, 1);
        canvas.line(bluetoothX + 4 - region.x, mainY(11) - region.y,
                    bluetoothX - region.x, bottom - region.y, color, 1);

        int signalBars = 0;
        if (systemStatus.bleConnected) {
            signalBars = systemStatus.bleRssiDbm >= -60 ? 3 :
                         systemStatus.bleRssiDbm >= -75 ? 2 :
                         systemStatus.bleRssiDbm >= -90 ? 1 : 0;
        }
        for (int bar = 0; bar < 3; ++bar) {
            const int height = 3 + bar * 3;
            canvas.fillRect(310 + bar * 4 - region.x, mainY(14) - height - region.y,
                            2, height, bar < signalBars ? color : colors::Muted);
        }
    }
}

void HudRenderer::renderSystemStatus(Canvas &canvas, const Rect &region,
                                     const SystemStatusSnapshot &systemStatus,
                                     const DeviceSettings &settings) {
    canvas.clear(colors::Background);
    const uint16_t fg = foreground(settings);
    canvas.fontText(0 - region.x, screenY(7) - region.y, "TRẠNG THÁI",
                    assets::kTextMedium, fg, layout::Width, true);

    // Battery body and terminal. The fill is proportional to the estimated
    // single-cell LiPo charge; an X marks an unavailable/non-battery reading.
    constexpr int batteryX = 25;
    const int batteryY = screenY(47);
    constexpr int batteryWidth = 52;
    constexpr int batteryHeight = 27;
    const uint16_t batteryColor = systemStatus.batteryPresent
        ? (systemStatus.batteryPercent <= 15 ? colors::Red
           : systemStatus.batteryPercent <= 35 ? colors::Amber : colors::Green)
        : colors::Muted;
    canvas.fillRect(batteryX - region.x, batteryY - region.y,
                    batteryWidth, batteryHeight, batteryColor);
    canvas.fillRect(batteryX + 3 - region.x, batteryY + 3 - region.y,
                    batteryWidth - 6, batteryHeight - 6, colors::Background);
    canvas.fillRect(batteryX + batteryWidth - region.x, batteryY + 8 - region.y,
                    5, batteryHeight - 16, batteryColor);
    if (systemStatus.batteryPresent) {
        const int fillWidth = (batteryWidth - 10) * systemStatus.batteryPercent / 100;
        canvas.fillRect(batteryX + 5 - region.x, batteryY + 5 - region.y,
                        fillWidth, batteryHeight - 10, batteryColor);
    } else {
        canvas.line(batteryX + 8 - region.x, batteryY + 6 - region.y,
                    batteryX + batteryWidth - 8 - region.x,
                    batteryY + batteryHeight - 6 - region.y, colors::Red, 3);
        canvas.line(batteryX + batteryWidth - 8 - region.x, batteryY + 6 - region.y,
                    batteryX + 8 - region.x,
                    batteryY + batteryHeight - 6 - region.y, colors::Red, 3);
    }
    char batteryText[24];
    if (systemStatus.batteryPresent)
        std::snprintf(batteryText, sizeof(batteryText), "PIN %u%%",
                      static_cast<unsigned>(systemStatus.batteryPercent));
    else
        std::snprintf(batteryText, sizeof(batteryText), "KHÔNG CÓ PIN");
    canvas.fontText(95 - region.x, screenY(49) - region.y, batteryText,
                    assets::kTextMedium,
                    batteryColor, 215, false);

    // Bluetooth rune plus four qualitative signal bars.
    constexpr int bluetoothX = 49;
    const int bluetoothTop = screenY(92);
    const int bluetoothBottom = screenY(132);
    const uint16_t bluetoothColor = bleSignalColor(systemStatus);
    canvas.line(bluetoothX - region.x, bluetoothTop - region.y,
                bluetoothX - region.x, bluetoothBottom - region.y, bluetoothColor, 3);
    canvas.line(bluetoothX - region.x, bluetoothTop - region.y,
                bluetoothX + 13 - region.x, screenY(103) - region.y, bluetoothColor, 3);
    canvas.line(bluetoothX + 13 - region.x, screenY(103) - region.y,
                bluetoothX - 10 - region.x, screenY(122) - region.y, bluetoothColor, 3);
    canvas.line(bluetoothX - 10 - region.x, screenY(101) - region.y,
                bluetoothX + 13 - region.x, screenY(122) - region.y, bluetoothColor, 3);
    canvas.line(bluetoothX + 13 - region.x, screenY(122) - region.y,
                bluetoothX - region.x, bluetoothBottom - region.y, bluetoothColor, 3);

    int signalBars = 0;
    if (systemStatus.bleConnected) {
        signalBars = systemStatus.bleRssiDbm >= -55 ? 4 :
                     systemStatus.bleRssiDbm >= -67 ? 3 :
                     systemStatus.bleRssiDbm >= -78 ? 2 :
                     systemStatus.bleRssiDbm >= -90 ? 1 : 0;
    }
    for (int bar = 0; bar < 4; ++bar) {
        const int height = 5 + bar * 5;
        canvas.fillRect(69 + bar * 6 - region.x, screenY(132) - height - region.y,
                        4, height, bar < signalBars ? bluetoothColor : colors::Muted);
    }
    char bleText[28];
    if (systemStatus.bleConnected)
        std::snprintf(bleText, sizeof(bleText), "BLE %d dBm",
                      static_cast<int>(systemStatus.bleRssiDbm));
    else
        std::snprintf(bleText, sizeof(bleText), "BLE CHƯA KẾT NỐI");
    canvas.fontText(100 - region.x, screenY(102) - region.y, bleText,
                    assets::kTextMedium, bluetoothColor, 210, false);
}

void HudRenderer::renderStatus(Canvas &canvas, const Rect &region, const HudState &state, const DeviceSettings &settings) {
    canvas.clear(colors::Background);
    if (kCydDisplay) {
        const int left = 119 - region.x;
        const uint16_t accent = state.signalStale ? colors::Amber : routeColor(settings);
        canvas.colorBitmap(13 - region.x, 70 - region.y, assets::kBootIcon);
        canvas.fillRect(111 - region.x, 80 - region.y, 1, 79, kDivider);
        canvas.fontText(left, 79 - region.y, "WazeHUD", assets::kTextLarge, foreground(settings), 192);
        const char *message = state.signalStale ? "Mất tín hiệu"
            : state.connected ? "Chờ dữ liệu" : "Chờ kết nối";
        const char *hint = state.connected ? "Kiểm tra Waze Mod" : "Chọn WazeHUD trong Waze Mod";
        canvas.fillCircle(left + 4, 130 - region.y, 3, accent);
        canvas.fontText(left + 13, 119 - region.y, message, assets::kTextMedium, accent, 180);
        canvas.fontText(left, 151 - region.y, hint, assets::kTextSmall, kSecondaryInk, 192);
        return;
    }
    canvas.colorBitmap(16 - region.x, screenY(25) - region.y, assets::kBootIcon);
    constexpr int copyX = 120;
    constexpr int copyWidth = 190;
    canvas.fontText(copyX - region.x, screenY(34) - region.y, "WazeHUD", assets::kTextLarge,
                    colors::Foreground, copyWidth, true);
    const char *status = state.signalStale ? "Mất tín hiệu" : state.connected ? "Đã kết nối" : "Đang chờ thiết bị";
    const uint16_t statusColor = state.signalStale ? colors::Amber : state.connected ? colors::Green : colors::Muted;
    canvas.fontText(copyX - region.x, screenY(73) - region.y, status, assets::kTextMedium,
                    statusColor, copyWidth, true);
    const char *detail = state.signalStale ? "Đang đợi dữ liệu" : state.connected ? "Đang chờ WazeMod" : "Đang chờ kết nối";
    canvas.fontText(copyX - region.x, screenY(103) - region.y, detail, assets::kTextSmall,
                    foreground(settings), copyWidth, true);
}

void HudRenderer::renderManeuver(Canvas &canvas, const HudState &state, const DeviceSettings &settings) {
    canvas.clear(colors::Panel);
    const uint16_t fg = kCydDisplay ? routeColor(settings) : foreground(settings);
    drawManeuverIcon(canvas,state.maneuver,state.roundaboutExit,fg);
    char distance[16]; formatDistance(state.maneuverDistanceM,distance,sizeof(distance));
    if (kCydDisplay) {
        char *unit = std::strchr(distance, ' ');
        if (!unit) return;
        *unit++ = 0;
        const bool expanded = useExpandedMain();
        const auto &preferred = expanded ? assets::kTextLarge : assets::kTextMedium;
        const auto &font = canvas.fontTextWidth(distance, preferred) <= 75
            ? preferred : expanded ? assets::kTextMedium : assets::kTextSmall;
        canvas.fontText(5, expanded ? 117 : 101, distance, font, foreground(settings), 75, true);
        canvas.fontText(5, expanded ? 148 : 124, unit,
                        expanded ? assets::kTextMedium : assets::kTextSmall, fg, 75, true);
    } else {
        canvas.fontText(2, mainY(108), distance, assets::kTextSmall, fg, 81, true);
    }
}

void HudRenderer::renderSpeed(Canvas &canvas, const HudState &state, const DeviceSettings &settings) {
    canvas.clear(colors::Background);
    const uint16_t color = firmwareOverspeed(state, settings) ? colors::Red : foreground(settings);
    const int effectiveSpeed = adjustedSpeed(state.speedKmh, settings);
    char speed[12]; std::snprintf(speed, sizeof(speed), "%d", std::clamp(effectiveSpeed, 0, 999));
    const bool expanded = useExpandedMain();
    const int width = canvas.width() - 4;
    const auto &font = expanded && canvas.fontTextWidth(speed, assets::kCydCurrentSpeed) <= width
        ? assets::kCydCurrentSpeed : assets::kNumberLarge;
    const int speedY = expanded ? 89 - font.lineHeight / 2 : mainY(kCydDisplay ? 43 : 26);
    canvas.fontText(2, speedY, speed, font, color, width, true);
    canvas.fontText(2, expanded ? 125 : mainY(kCydDisplay ? 99 : 90), "km/h",
                    expanded ? assets::kTextMedium : assets::kTextSmall, colors::Muted, width, true);
}

void HudRenderer::renderLimitPrimary(Canvas &canvas, const HudState &state,
                                     const DeviceSettings &settings) {
    canvas.clear(colors::Panel);
    const bool expanded = useExpandedMain();
    constexpr int signX = 60;
    const int signY = expanded ? 67 : kCydDisplay ? 57 : 59;
    constexpr int outerRadius = 54;
    constexpr int innerRadius = 43;

    if (kCydDisplay && state.speedLimitKmh > 0) {
        drawCydSpeedSign(canvas, signX, signY, state.speedLimitKmh,
                         assets::kCydCurrentLimitPrimary, assets::kNumberLarge);
    } else if (state.speedLimitKmh > 0) {
        canvas.fillCircle(signX, signY, outerRadius, colors::Red);
        canvas.fillCircle(signX, signY, innerRadius, colors::White);
        char limit[5];
        std::snprintf(limit, sizeof(limit), "%d", state.speedLimitKmh);
        canvas.fontText(signX - innerRadius,
                        signY - assets::kNumberLarge.lineHeight / 2,
                        limit, assets::kNumberLarge, colors::Black,
                        innerRadius * 2, true);
    } else if (assets::kNoSpeedCurrent.pixels && assets::kNoSpeedCurrent.alpha) {
        canvas.colorBitmap(signX - assets::kNoSpeedCurrent.width / 2,
                           signY - assets::kNoSpeedCurrent.height / 2,
                           assets::kNoSpeedCurrent);
    }

    if (kCydDisplay && state.hasMinimumSpeed) {
        drawCydSpeedSign(canvas, expanded ? signX : 112, expanded ? 156 : 119,
                         state.minimumSpeedKmh, assets::kCydMinimumLimitCompact,
                         assets::kNumberMedium, colors::White);
    }

    const int effectiveSpeed = adjustedSpeed(state.speedKmh, settings);
    char speed[12];
    std::snprintf(speed, sizeof(speed), "%d", std::clamp(effectiveSpeed, 0, 999));
    const uint16_t speedColor = firmwareOverspeed(state, settings)
        ? colors::Red : foreground(settings);
    const bool speedBelowSign = kCydDisplay && !expanded && state.hasMinimumSpeed;
    canvas.fontText(speedBelowSign ? 15 : 96, expanded ? 147 : speedBelowSign ? 117 : 101,
                    speed, assets::kNumberMedium, speedColor, 42, true);
}

namespace {
// Lead-vehicle distance and the xADAS warning share the same glyph.
void drawGapBadge(Canvas &canvas, int x, int y, int width, int height, const HudState &state) {
    const uint16_t fill = state.gapTooClose ? colors::Amber : colors::Blue;
    char value[16]; formatDistance(state.gapMeters, value, sizeof(value));
    if (kCydDisplay) {
        const uint16_t accent = state.gapTooClose ? colors::Amber : kRouteCyan;
        const uint16_t numberColor = state.gapTooClose ? colors::Amber : kLightInk;
        const auto &icon = assets::kCydLeadGap;
        char *unit = std::strchr(value, ' ');
        if (!unit) return;
        *unit++ = 0;
        canvas.fillRect(x + 4, y, width - 8, 1, kDivider);
        if (height >= assets::kNumberLarge.lineHeight + icon.height + 4) {
            const auto &font = std::strchr(value, '.') ||
                               canvas.fontTextWidth(value, assets::kNumberLarge) > width - 8
                ? assets::kCydGapNumber : assets::kNumberLarge;
            const int contentY = y + (height - font.lineHeight - icon.height) / 2;
            canvas.fontText(x + 4, contentY, value, font, numberColor, width - 8, true);
            const int unitWidth = canvas.fontTextWidth(unit, assets::kTextMedium);
            const int legendX = x + (width - icon.width - 4 - unitWidth) / 2;
            const int legendY = contentY + font.lineHeight;
            canvas.alphaMask(legendX, legendY, icon, accent);
            canvas.fontText(legendX + icon.width + 4, legendY + (icon.height - assets::kTextMedium.lineHeight) / 2,
                            unit, assets::kTextMedium, accent);
            return;
        }
        const int textLeft = x + 4 + icon.width;
        const int textWidth = width - icon.width - 8;
        const auto &font = canvas.fontTextWidth(value, assets::kCydGapNumber) <= textWidth
            ? assets::kCydGapNumber : assets::kTextMedium;
        const int numberY = y + (height - font.lineHeight - assets::kTextSmall.lineHeight) / 2 + 1;
        canvas.alphaMask(x + 4, y + (height - icon.height) / 2, icon, accent);
        canvas.fontText(textLeft, numberY, value, font, numberColor, textWidth, true);
        canvas.fontText(textLeft, numberY + font.lineHeight - 1, unit,
                        assets::kTextSmall, accent, textWidth, true);
        return;
    }
    canvas.fillRect(x, y, width, height, fill);
    canvas.fontText(x, y + (height - assets::kTextMedium.lineHeight) / 2, value,
                    assets::kTextMedium, state.gapTooClose ? colors::Black : colors::White,
                    width, true);
}
}  // namespace

void HudRenderer::renderLimits(Canvas &canvas, const HudState &state, const DeviceSettings &) {
    canvas.clear(colors::Panel);
    const bool expanded = useExpandedMain();
    const int signY = expanded ? 70 : state.hasMinimumSpeed ? 58 : 66;
    if (kCydDisplay && state.speedLimitKmh > 0) {
        drawCydSpeedSign(canvas, 30, signY, state.speedLimitKmh,
                         assets::kCydCurrentLimitCompact, assets::kNumberMedium);
    } else if (state.speedLimitKmh > 0) {
        const assets::ColorBitmap *sign = speedLimitAsset(state.speedLimitKmh, SpeedSignContext::Current);
        if (sign && sign->pixels && sign->alpha) {
            canvas.colorBitmap(30 - sign->width / 2, mainY(48) - sign->height / 2, *sign);
        } else {
            canvas.fillCircle(30,mainY(48),30,colors::White);
            canvas.circle(30,mainY(48),30,colors::Red,6);
            char value[5]; std::snprintf(value,sizeof(value),"%d",state.speedLimitKmh);
            canvas.fontText(0,mainY(48)-assets::kNumberMedium.lineHeight/2,value,
                            assets::kNumberMedium,colors::Black,60,true);
        }
    } else if (assets::kNoSpeedCurrent.pixels && assets::kNoSpeedCurrent.alpha) {
        canvas.colorBitmap(30 - assets::kNoSpeedCurrent.width / 2,
                           (kCydDisplay ? signY : mainY(48)) - assets::kNoSpeedCurrent.height / 2,
                           assets::kNoSpeedCurrent);
    }
    if (kCydDisplay && state.hasMinimumSpeed) {
        drawCydSpeedSign(canvas, 30, expanded ? 145 : 119, state.minimumSpeedKmh, assets::kCydMinimumLimitCompact,
                         assets::kNumberMedium, colors::White);
    } else if (state.hasMinimumSpeed) {
        canvas.fillCircle(42,mainY(101),17,colors::Blue);
        char value[5]; std::snprintf(value,sizeof(value),"%d",state.minimumSpeedKmh);
        canvas.fontText(25,mainY(101)-assets::kNumberSmall.lineHeight/2,value,
                        assets::kNumberSmall,colors::White,34,true);
    }
}

void HudRenderer::renderAlerts(Canvas &canvas, const HudState &state, const DeviceSettings &settings) {
    canvas.clear(colors::Background);
    const bool activeZone = state.noPassingZone;
    const bool expanded = useExpandedMain();
    const int alertOffset = expanded && !state.hasGap ? 16 : 0;
    const int upcomingOffset = expanded ? 28 : 0;
    const AlertState primary = primaryAlert(state);
    if (primary.kind != AlertKind::None) {
        drawAlertIcon(canvas,47,mainY(kCydDisplay ? 44 : 34) + alertOffset,22,primary,true);
        char distance[16]; formatDistance(primary.distanceM,distance,sizeof(distance));
        canvas.fontText(2,mainY(kCydDisplay ? 69 : 60) + alertOffset,distance,
                        kCydDisplay && primary.kind != AlertKind::TrafficJam ? assets::kTextMedium : assets::kTextSmall,
                        alertDistanceColor(primary.distanceM, foreground(settings)),91,true);
        if (primary.kind == AlertKind::TrafficJam) {
            char trafficDetail[48];
            if (primary.trafficDelayMinutes >= 0)
                std::snprintf(trafficDetail, sizeof(trafficDetail), "%.20s +%d PH",
                              trafficSeverityLabel(primary.trafficSeverity),
                              primary.trafficDelayMinutes);
            else
                std::snprintf(trafficDetail, sizeof(trafficDetail), "%.20s",
                              trafficSeverityLabel(primary.trafficSeverity));
            canvas.fontText(1,mainY(kCydDisplay ? 85 : 78) + alertOffset,trafficDetail,assets::kTextSmall,
                            trafficSeverityColor(primary.trafficSeverity),93,true);
        }
    }

    if (state.hasGap) {
        // Gap to the lead vehicle takes over the "next alert" slot.
        if (expanded)
            drawGapBadge(canvas, 3, 103, 90, 87, state);
        else
            drawGapBadge(canvas, 3, mainY(kCydDisplay ? 100 : 96), 90, kCydDisplay ? 41 : 40, state);
    } else if (activeZone) {
        const AlertState upcoming = secondaryAlert(state);
        if (upcoming.kind != AlertKind::None) {
            drawAlertIcon(canvas,47,mainY(kCydDisplay ? 111 : 105) + upcomingOffset,13,upcoming,false);
            char distance[12]; formatDistance(upcoming.distanceM,distance,sizeof(distance));
            canvas.fontText(24,mainY(kCydDisplay ? 127 : 121) + upcomingOffset,distance,assets::kTextSmall,
                            alertDistanceColor(upcoming.distanceM, colors::Muted),47,true);
        }
    } else {
        const uint8_t count = std::min<uint8_t>(2,state.upcomingAlertCount);
        for (uint8_t index = 0; index < count; ++index) {
            drawAlertIcon(canvas,20 + index * 48,mainY(kCydDisplay ? 111 : 105) + upcomingOffset,13,
                          state.upcomingAlerts[index],false);
            char distance[12];
            formatDistance(state.upcomingAlerts[index].distanceM,distance,sizeof(distance));
            canvas.fontText(index * 48,mainY(kCydDisplay ? 127 : 121) + upcomingOffset,distance,assets::kTextSmall,
                            alertDistanceColor(state.upcomingAlerts[index].distanceM,
                                               colors::Muted),47,true);
        }
    }

}

void HudRenderer::renderGuidance(Canvas &canvas, const DeviceSettings &settings) {
    canvas.clear(colors::Panel);
    if (lanePositionMs_ == 0 || guidanceLaneCount_ == 0) return;

    constexpr int fullOpacity = 255;
    constexpr int slideDistance = 24;
    const int opacity = easedProgress(lanePositionMs_, kLaneTransitionMs);
    const int offset = (slideDistance * (fullOpacity - opacity) + fullOpacity / 2) / fullOpacity;
    canvas.setTranslation(settings.offsetX, settings.offsetY + offset);
    const uint16_t fg = fadeOnBlack(routeColor(settings), opacity);
    const uint16_t muted = fadeOnBlack(colors::Muted, opacity);
    const uint16_t divider = fadeOnBlack(kDivider, opacity);

    canvas.fillRect(7, 0, canvas.width() - 14, 1, divider);
    const bool showEta = guidanceEta_[0] != 0;
    if (showEta) {
        canvas.fillRect(kEtaWidth - 1, 7, 1, layout::GuidanceHeight - 14, divider);
        canvas.fontText(0, 2, "ETA", assets::kTextSmall, muted, kEtaWidth - 2, true);
        canvas.fontText(0, 21, guidanceEta_.data(), assets::kTextMedium, fg, kEtaWidth - 2, true);
    }
    const int start = showEta ? kEtaWidth : 0;
    const int available = canvas.width() - start - 6;
    const int spacing = std::min(24, available / guidanceLaneCount_);
    const int totalWidth = spacing * guidanceLaneCount_;
    const int firstX = start + (available - totalWidth) / 2 + spacing / 2 + 3;
    for (uint8_t index = 0; index < guidanceLaneCount_; ++index)
        drawGuidanceLane(canvas, firstX + index * spacing, spacing, guidanceLanes_[index], fg, muted);
}

void HudRenderer::renderStreet(Canvas &canvas, const HudState &state, const DeviceSettings &settings) {
    canvas.clear(colors::Panel);
    const bool noNavigation = settings.speedDisplayMode == SpeedDisplayMode::NoNavigation;
    const bool haveEta = !noNavigation && useExpandedMain() && state.eta[0] != 0;
    const int streetInset = haveEta ? kEtaWidth : 0;
    const int textY = std::max(0, (canvas.height() - assets::kTextMedium.lineHeight) / 2);
    const int64_t millis = localClockMillis(state);
    const int64_t second = millis == INT64_MIN ? INT64_MIN : millis / 1000LL;
    const bool haveClock = !noNavigation && second != INT64_MIN;
    if (settings.showStreet) {
        const char *street = displayStreet(state);
        if (marqueeActive_)
            canvas.fontText(streetInset + 5 - marqueeOffset_, textY, street, assets::kTextMedium,
                            foreground(settings), -1, false);
        else {
            const int width = noNavigation ? canvas.width() - 10 : (haveClock ? 248 : 310) - streetInset;
            canvas.fontText(streetInset + 5, textY, street, assets::kTextMedium,
                            foreground(settings), width, true);
        }
    }
    if (haveEta) {
        canvas.fillRect(0, -settings.offsetY, kEtaWidth, canvas.height(), colors::Panel);
        canvas.fontText(0, textY - 10, "ETA", assets::kTextSmall,
                        colors::Muted, kEtaWidth - 2, true);
        canvas.fontText(0, textY + 4, state.eta.data(), assets::kTextMedium, routeColor(settings),
                        kEtaWidth - 2, true);
        canvas.fillRect(kEtaWidth - 1, 7, 1, canvas.height() - 14, kDivider);
    }
    if (haveClock) {
        // Clip marquee pixels before painting the independent clock column.
        canvas.fillRect(255, -settings.offsetY, 65, canvas.height(), colors::Panel);
        if (kCydDisplay)
            canvas.fillRect(256, 7, 1, canvas.height() - 14, kDivider);
        const int64_t minute = second / 60;
        const int normalizedMinute = static_cast<int>((minute % 1440 + 1440) % 1440);
        const char separator = (millis % 1000LL) < 500LL ? ':' : ' ';
        char clock[8];
        std::snprintf(clock,sizeof(clock),"%02d%c%02d",
                      normalizedMinute / 60,separator,normalizedMinute % 60);
        canvas.fontText(260,textY,clock,assets::kTextMedium,kCydDisplay ? routeColor(settings) : colors::Muted,55,true);
    }
}

void HudRenderer::renderV3Sign(Canvas &canvas, const HudState &state) {
    canvas.clear(colors::Panel);
    const bool paired = kCydDisplay && state.hasMinimumSpeed;
    const int signX = paired ? 60 : canvas.width() / 2;
    const int signY = paired ? 58 : canvas.height() * 9 / 20;
    const int outerRadius = std::min(canvas.width() / 2 - 8, signY - 8);
    const int innerRadius = outerRadius * 4 / 5;

    if (kCydDisplay && state.speedLimitKmh > 0) {
        drawCydSpeedSign(canvas, signX, signY, state.speedLimitKmh,
                         paired ? assets::kCydCurrentLimitPrimary : assets::kCydCurrentLimitCruise,
                         assets::kNumberLarge);
    } else if (state.speedLimitKmh > 0) {
        canvas.fillCircle(signX, signY, outerRadius, colors::Red);
        canvas.fillCircle(signX, signY, innerRadius, colors::White);
        char limit[5];
        std::snprintf(limit, sizeof(limit), "%d", state.speedLimitKmh);
        canvas.fontText(signX - innerRadius, signY - assets::kNumberLarge.lineHeight / 2,
                        limit, assets::kNumberLarge, colors::Black, innerRadius * 2, true);
    } else if (assets::kNoSpeedCurrent.pixels && assets::kNoSpeedCurrent.alpha) {
        canvas.colorBitmap(signX - assets::kNoSpeedCurrent.width / 2,
                           signY - assets::kNoSpeedCurrent.height / 2,
                           assets::kNoSpeedCurrent);
    }

    if (paired) {
        const auto &minimum = assets::kCydMinimumLimitCruise;
        const int x = canvas.width() - minimum.width / 2 - 5;
        const int y = canvas.height() - minimum.height / 2 - 5;
        drawCydSpeedSign(canvas, x, y, state.minimumSpeedKmh, minimum,
                         assets::kNumberMedium, colors::White);
    } else if (state.hasMinimumSpeed) {
        constexpr int radius = 24;
        const int x = canvas.width() - radius - 3;
        const int y = std::min(signY + outerRadius - radius / 2, canvas.height() - radius - 2);
        canvas.fillCircle(x, y, radius + 2, colors::White);
        canvas.fillCircle(x, y, radius, colors::Blue);
        char value[5];
        std::snprintf(value, sizeof(value), "%d", state.minimumSpeedKmh);
        canvas.fontText(x - radius, y - assets::kNumberMedium.lineHeight / 2, value,
                        assets::kNumberMedium, colors::White, radius * 2, true);
    }
}

void HudRenderer::renderV3Speed(Canvas &canvas, const HudState &state,
                                const DeviceSettings &settings) {
    canvas.clear(colors::Panel);
    const uint16_t color = firmwareOverspeed(state, settings) ? colors::Red : foreground(settings);
    const int effectiveSpeed = adjustedSpeed(state.speedKmh, settings);
    char speed[12]; std::snprintf(speed, sizeof(speed), "%d", std::clamp(effectiveSpeed, 0, 999));
    const int speedY = canvas.height() * (kCydDisplay ? 10 : 9) / 20 - assets::kNumberLarge.lineHeight / 2;
    canvas.fontText(2,speedY,speed,assets::kNumberLarge,color,canvas.width()-4,true);
    canvas.fontText(2,speedY + assets::kNumberLarge.lineHeight + 4,"km/h",assets::kTextSmall,
                    colors::Muted,canvas.width()-4,true);
}

void HudRenderer::renderV3Alert(Canvas &canvas, const HudState &state,
                                const DeviceSettings &settings, bool primary) {
    canvas.clear(colors::Panel);
    if (!primary && state.hasGap) {
        drawGapBadge(canvas, 2, 4, canvas.width() - 4, canvas.height() - 8, state);
        return;
    }
    const AlertState alert = primary ? primaryAlert(state) : secondaryAlert(state);
    if (alert.kind == AlertKind::None) return;
    char distance[16]; formatDistance(alert.distanceM,distance,sizeof(distance));
    if (primary) {
        // Large icon above a large distance, centered in the cell.
        const int iconY = canvas.height() * 2 / 5;
        drawAlertIcon(canvas,canvas.width()/2,iconY,22,alert,true);
        canvas.fontText(2,iconY + 34,distance,assets::kTextMedium,
                        alertDistanceColor(alert.distanceM, foreground(settings)),
                        canvas.width()-4,true);
        return;
    }
    // Small icon on the left, distance on the right.
    const int iconX = canvas.width() / 4 + 2;
    const int centerY = canvas.height() / 2;
    drawAlertIcon(canvas,iconX,centerY,13,alert,false);
    canvas.fontText(canvas.width()/2,centerY - assets::kTextSmall.lineHeight/2,distance,
                    assets::kTextSmall,alertDistanceColor(alert.distanceM, foreground(settings)),
                    canvas.width()/2 - 2,true);
}

void HudRenderer::renderV3Bar(Canvas &canvas, const HudState &state,
                              const DeviceSettings &settings) {
    // Speed as a fraction of the limit; full red bar when over the limit.
    canvas.clear(colors::Panel);
    constexpr int marginX = 20;
    const int barHeight = kCydDisplay ? 8 : 16;
    const int x = marginX;
    const int y = (canvas.height() - barHeight) / 2;
    const int width = canvas.width() - 2 * marginX;
    const uint16_t fg = foreground(settings);
    canvas.fillRect(x, y, width, barHeight, kCydDisplay ? kDivider : fg);
    canvas.fillRect(x + 2, y + 2, width - 4, barHeight - 4, colors::Background);
    if (state.speedLimitKmh <= 0) return;
    const bool over = firmwareOverspeed(state, settings);
    const int inner = width - 6;
    const int effectiveSpeed = adjustedSpeed(state.speedKmh, settings);
    const int fill = over ? inner
        : inner * std::clamp(effectiveSpeed, 0, state.speedLimitKmh) / state.speedLimitKmh;
    canvas.fillRect(x + 3, y + 3, fill, barHeight - 6, over ? colors::Red : kCydDisplay ? routeColor(settings) : colors::Blue);
}

namespace {
constexpr int16_t kBorderThickness = 3;
// Edge A: Cạnh trên (Top)
constexpr Rect kEdgeA{0, 0, layout::Width, kBorderThickness};
// Edge D: Cạnh dưới (Bottom)
constexpr Rect kEdgeD{0, static_cast<int16_t>(layout::Height - kBorderThickness),
                      layout::Width, kBorderThickness};
// Edge C: Cạnh trái (Left)
constexpr Rect kEdgeC{0, kBorderThickness, kBorderThickness,
                      static_cast<int16_t>(layout::Height - 2 * kBorderThickness)};
// Edge B: Cạnh phải (Right)
constexpr Rect kEdgeB{static_cast<int16_t>(layout::Width - kBorderThickness), kBorderThickness,
                      kBorderThickness, static_cast<int16_t>(layout::Height - 2 * kBorderThickness)};

constexpr uint8_t kMaskEdgeA = 1U << 0;
constexpr uint8_t kMaskEdgeB = 1U << 1;
constexpr uint8_t kMaskEdgeD = 1U << 2;
constexpr uint8_t kMaskEdgeC = 1U << 3;
}  // namespace

void HudRenderer::drawBorderEdge(const Rect &edge, uint16_t color) {
    const Rect physical = layout::physicalRect(edge);
    const int pixelCount = physical.width * physical.height;
    std::fill(buffer_, buffer_ + pixelCount, color);
    DisplayDriver::instance().drawRegion(physical, buffer_);
}

void HudRenderer::renderOverspeedBorder(const HudState &state, const DeviceSettings &settings, bool forceRedraw) {
    const bool isOverspeed =
#if CONFIG_WAZE_HUD_DISPLAY_CYD_28
        settings.overspeedBorder &&
#endif
        !SystemStatus::instance().snapshot().visible &&
        state.connected && state.hasProducerState &&
        (state.overSpeed || firmwareOverspeed(state, settings));

    // Too-close gap warning reuses the border but is independent of the
    // overspeed-border setting; overspeed (red) takes precedence over it (amber).
    const bool isGapWarning =
        !SystemStatus::instance().snapshot().visible &&
        state.connected && state.hasProducerState && state.hasGap && state.gapTooClose;
    const uint16_t borderColor = isOverspeed ? colors::Red : colors::Amber;

    if (!isOverspeed && !isGapWarning) {
        if (previousBorderMask_ != 0) {
            if (previousBorderMask_ & kMaskEdgeA) drawBorderEdge(kEdgeA, 0x0000);
            if (previousBorderMask_ & kMaskEdgeB) drawBorderEdge(kEdgeB, 0x0000);
            if (previousBorderMask_ & kMaskEdgeD) drawBorderEdge(kEdgeD, 0x0000);
            if (previousBorderMask_ & kMaskEdgeC) drawBorderEdge(kEdgeC, 0x0000);
            previousBorderMask_ = 0;
        }
        overspeedBorderActive_ = false;
        return;
    }

    overspeedBorderActive_ = true;

    // Chu kỳ 500ms (2 Hz):
    // 0..199ms: Segment 1 (C -> A -> B) sáng đỏ (Trái, Trên, Phải), D tắt
    // 200..249ms: Nghỉ tắt (dark gap)
    // 250..449ms: Segment 2 (B -> D -> C) sáng đỏ (Phải, Dưới, Trái), A tắt
    // 450..499ms: Nghỉ tắt (dark gap)
    const uint64_t nowMs = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    const uint64_t phase = nowMs % 500ULL;
    uint8_t targetMask = 0;

    if (phase < 200ULL) {
        targetMask = kMaskEdgeC | kMaskEdgeA | kMaskEdgeB;
    } else if (phase >= 250ULL && phase < 450ULL) {
        targetMask = kMaskEdgeB | kMaskEdgeD | kMaskEdgeC;
    } else {
        targetMask = 0;
    }

    auto updateEdge = [this, targetMask, forceRedraw, borderColor](uint8_t bit, const Rect &edge) {
        const bool shouldBeOn = (targetMask & bit) != 0;
        const bool wasOn = (previousBorderMask_ & bit) != 0;
        if (shouldBeOn != wasOn || (shouldBeOn && forceRedraw)) {
            drawBorderEdge(edge, shouldBeOn ? borderColor : 0x0000);
        }
    };

    updateEdge(kMaskEdgeA, kEdgeA);
    updateEdge(kMaskEdgeB, kEdgeB);
    updateEdge(kMaskEdgeD, kEdgeD);
    updateEdge(kMaskEdgeC, kEdgeC);

    previousBorderMask_ = targetMask;
}

}  // namespace waze_hud
