#include "display/hud_renderer.h"

#include "assets/speed_assets.h"
#include "display/colors.h"
#include "display/display_driver.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace waze_hud {
namespace {
constexpr char kTag[] = "DISPLAY";
constexpr int kContextWidth = 152;
constexpr int kContextCenterX = kContextWidth / 2;
constexpr int kContextIconX = 42;
constexpr int kContextDistanceX = 80;
constexpr int kSidePadding = 8;
constexpr int kManeuverTextWidth = kContextWidth - 2 * kSidePadding;
constexpr int kManeuverArrowY = 42;
constexpr int kManeuverArrowBesideLimitsX = 36;
constexpr int kSpeedLeft = kContextWidth + 4;
constexpr int kSpeedWidth = layout::Width - kSidePadding - kSpeedLeft;
constexpr int kSpeedCenterX = kSpeedLeft + kSpeedWidth / 2;
constexpr int64_t kOverspeedHalfPeriodUs = 500000;
constexpr int64_t kContextTransitionDurationUs = 180000;
constexpr int kContextSlidePixels = 12;
constexpr int64_t kLastClockSecond = 253402300799;  // 9999-12-31 23:59:59

AlertState primaryAlert(const HudState &state) {
    if (state.noPassingZone) {
        AlertState alert{};
        alert.kind = AlertKind::NoPassing;
        alert.distanceM = state.noPassingRemainingM;
        return alert;
    }
    return state.nearestAlert;
}

bool hasAlert(const AlertState &alert) {
    return alert.kind != AlertKind::None;
}

bool hasManeuver(const HudState &state) {
    return state.navigationActive && state.maneuver != Maneuver::None &&
           state.maneuverDistanceM >= 0;
}

bool isDualSpeedLimit(const HudState &state) {
    return state.hasMinimumSpeed && state.minimumSpeedKmh > 0 && state.speedLimitKmh > 0;
}

bool isOverspeed(const HudState &state, const DeviceSettings &settings) {
    if (state.speedLimitKmh <= 0) return false;
    const int64_t threshold = std::max<int64_t>(0, static_cast<int64_t>(state.speedLimitKmh) +
                                                      settings.overspeedOffsetKmh);
    return state.speedKmh > threshold;
}

void drawOverspeedBorder(Canvas &canvas) {
    const bool portrait = canvas.width() == layout::Portrait.width;
    const int left = portrait ? 5 : kSpeedLeft - 5;
    const int right = portrait ? canvas.width() - 7 : kSpeedLeft + kSpeedWidth + 1;
    constexpr int top = 6;
    constexpr int bottom = layout::Height - 7;
    constexpr int thickness = 2;
    const int width = right - left + thickness;
    constexpr int height = bottom - top;
    canvas.fillRect(left, top, width, thickness, colors::Red);
    canvas.fillRect(left, bottom, width, thickness, colors::Red);
    canvas.fillRect(left, top, thickness, height, colors::Red);
    canvas.fillRect(right, top, thickness, height, colors::Red);
}

int64_t parkedClockMinute(const HudState &state) {
    if (state.speedKmh != 0 || state.speedLimitKmh > 0 ||
        state.clockUnixSeconds <= 0 || state.clockUnixSeconds > kLastClockSecond) return -1;

    const auto nowMs = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    const auto elapsedSeconds = nowMs >= state.clockSyncMonotonicMs
        ? static_cast<int64_t>((nowMs - state.clockSyncMonotonicMs) / 1000) : 0;
    const int64_t localSeconds = state.clockUnixSeconds + elapsedSeconds + state.timezoneOffsetMinutes * 60LL;
    return localSeconds >= 0 && localSeconds <= kLastClockSecond ? localSeconds / 60 : -1;
}

void drawParkedClock(Canvas &canvas, int64_t localMinute) {
    const std::time_t localSeconds = static_cast<std::time_t>(localMinute * 60);
    std::tm localTime{};
    if (!gmtime_r(&localSeconds, &localTime)) return;

    char time[6]{};
    char date[11]{};
    std::strftime(time, sizeof(time), "%H:%M", &localTime);
    std::strftime(date, sizeof(date), "%d/%m/%Y", &localTime);
    canvas.fontText(kSpeedLeft, 38, time, assets::kClockDigits, colors::White, kSpeedWidth, true);
    canvas.fontText(kSpeedLeft, 111, date, assets::kTextMedium, colors::Muted, kSpeedWidth, true);
}

void formatDistance(char (&distance)[16], int meters) {
    if (meters < 1000) std::snprintf(distance, sizeof(distance), "%d m", meters);
    else if (meters < 10000) std::snprintf(distance, sizeof(distance), "%.1f km", meters / 1000.0);
    else std::snprintf(distance, sizeof(distance), "%d km", meters / 1000 + (meters % 1000 >= 500));
}

void renderDistance(Canvas &canvas, int meters, int centerY) {
    if (meters < 0) return;
    char distance[16];
    formatDistance(distance, meters);
    constexpr int width = kContextWidth - kContextDistanceX - kSidePadding;
    const auto &font = canvas.fontTextWidth(distance, assets::kTextLarge) <= width
        ? assets::kTextLarge : assets::kTextMedium;
    canvas.fontText(kContextDistanceX, centerY - font.lineHeight / 2,
                    distance, font, colors::White, width);
}

void drawManeuverDistance(Canvas &canvas, int meters) {
    if (meters < 0) return;
    char distance[16];
    formatDistance(distance, meters);
    char *space = std::strchr(distance, ' ');
    *space = '\0';
    const char *unit = space + 1;
    constexpr int gap = 6;
    constexpr int distanceY = 75;
    const auto &digits = assets::kManeuverDigits;
    const auto &unitFont = assets::kTextMedium;
    const int digitsWidth = canvas.fontTextWidth(distance, digits);
    const int totalWidth = digitsWidth + gap + canvas.fontTextWidth(unit, unitFont);
    if (totalWidth <= kManeuverTextWidth) {
        const int left = kContextCenterX - totalWidth / 2;
        canvas.fontText(left, distanceY, distance, digits, colors::White);
        canvas.fontText(left + digitsWidth + gap, distanceY + digits.lineHeight - unitFont.lineHeight,
                        unit, unitFont, colors::White);
        return;
    }

    *space = ' ';
    const auto &font = canvas.fontTextWidth(distance, assets::kTextLarge) <= kManeuverTextWidth
        ? assets::kTextLarge : assets::kTextMedium;
    canvas.fontText(kSidePadding, distanceY + (digits.lineHeight - font.lineHeight) / 2,
                    distance, font, colors::White, kManeuverTextWidth, true);
}

void drawNextStreet(Canvas &canvas, const char *name) {
    if (name[0] == '\0') return;
    if (canvas.fontTextWidth(name, assets::kTextMedium) <= kManeuverTextWidth) {
        canvas.fontText(kSidePadding, 128, name, assets::kTextMedium, colors::Foreground, kManeuverTextWidth, true);
        return;
    }

    const auto &font = assets::kTextSmall;
    if (canvas.fontTextWidth(name, font) <= kManeuverTextWidth) {
        canvas.fontText(kSidePadding, 132, name, font, colors::Foreground, kManeuverTextWidth, true);
        return;
    }

    char wrapped[kMaxStreetUtf8Bytes + 1];
    std::snprintf(wrapped, sizeof(wrapped), "%s", name);
    char *split = nullptr;
    for (char *space = std::strchr(wrapped, ' '); space; space = std::strchr(space + 1, ' ')) {
        *space = '\0';
        const bool fits = canvas.fontTextWidth(wrapped, font) <= kManeuverTextWidth;
        *space = ' ';
        if (!fits) break;
        if (space != wrapped) split = space;
    }

    const char *secondLine = nullptr;
    if (split) {
        *split = '\0';
        secondLine = split + 1;
        while (*secondLine == ' ') ++secondLine;
    }
    canvas.fontText(kSidePadding, secondLine ? 124 : 132, wrapped, font,
                    colors::Foreground, kManeuverTextWidth, true);
    if (secondLine) {
        canvas.fontText(kSidePadding, 141, secondLine, font, colors::Foreground, kManeuverTextWidth, true);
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

void arrowHead(Canvas &canvas, int x, int y, int dx, int dy) {
    if (std::abs(dx) >= std::abs(dy)) {
        const int sign = dx >= 0 ? 1 : -1;
        canvas.line(x, y, x - sign * 9, y - 7, colors::White, 3);
        canvas.line(x, y, x - sign * 9, y + 7, colors::White, 3);
    } else {
        const int sign = dy >= 0 ? 1 : -1;
        canvas.line(x, y, x - 7, y - sign * 9, colors::White, 3);
        canvas.line(x, y, x + 7, y - sign * 9, colors::White, 3);
    }
}

void drawTurnFallback(Canvas &canvas, int x, int y, Maneuver maneuver) {
    // f205389 primitive geometry, translated into the current 60px icon slot.
    int endX, endY;
    switch (maneuver) {
        case Maneuver::SlightLeft: endX = 9; endY = 8; break;
        case Maneuver::SlightRight: endX = 51; endY = 8; break;
        case Maneuver::SharpLeft: endX = 2; endY = 39; break;
        case Maneuver::SharpRight: endX = 58; endY = 39; break;
        default: return;
    }
    canvas.line(x + 30, y + 58, x + 30, y + 35, colors::White, 5);
    canvas.line(x + 30, y + 35, x + endX, y + endY, colors::White, 5);
    arrowHead(canvas, x + endX, y + endY, endX - 30, endY - 35);
}

const assets::ColorBitmap *alertAsset(AlertKind kind) {
    const uint8_t code = static_cast<uint8_t>(kind);
    for (std::size_t index = 0; index < assets::kAlertAssetCount; ++index) {
        const assets::AlertAssetSet &entry = assets::kAlertAssets[index];
        if (entry.code == code) return entry.large;
    }
    return nullptr;
}

const assets::ColorBitmap *trafficJamAsset(uint8_t severity) {
    switch (severity) {
        case 1: return &assets::kAlertTrafficJam1Large;
        case 2: return &assets::kAlertTrafficJam2Large;
        case 4: case 5: return &assets::kAlertTrafficJam4Large;
        default: return alertAsset(AlertKind::TrafficJam);
    }
}

const assets::ColorBitmap *alertBitmap(const AlertState &alert) {
    const auto *bitmap = alert.kind == AlertKind::TrafficJam
        ? trafficJamAsset(alert.trafficSeverity) : alertAsset(alert.kind);
    return bitmap ? bitmap : alertAsset(AlertKind::Hazard);
}

void drawSpeedLimitSign(Canvas &canvas, int centerX, int centerY, int speedLimit,
                        const assets::SpeedSignStyle &style, bool minimum = false) {
    const auto drawDisc = [&](const assets::AlphaMask &disc, uint16_t color) {
        canvas.alphaMask(centerX - disc.width / 2, centerY - disc.height / 2, disc, color);
    };
    drawDisc(style.rim, colors::White);
    drawDisc(style.face, minimum ? colors::Blue : colors::Red);
    if (!minimum) drawDisc(style.center, colors::White);

    char limitStr[4] = "?";
    if (speedLimit > 0 && speedLimit <= 999)
        std::snprintf(limitStr, sizeof(limitStr), "%d", speedLimit);
    const int textWidth = style.center.width;
    canvas.fontText(centerX - textWidth / 2, centerY - style.digits.lineHeight / 2,
                    limitStr, style.digits, minimum ? colors::White : colors::Black, textWidth, true);
}

void drawLimitsBesideTurn(Canvas &canvas, const HudState &state) {
    if (isDualSpeedLimit(state)) {
        drawSpeedLimitSign(canvas, 88, kManeuverArrowY, state.speedLimitKmh, assets::kSpeedSignManeuver);
        drawSpeedLimitSign(canvas, 130, kManeuverArrowY, state.minimumSpeedKmh, assets::kSpeedSignManeuver, true);
    } else {
        drawSpeedLimitSign(canvas, 108, kManeuverArrowY, state.speedLimitKmh, assets::kSpeedSignCompact);
    }
}

void drawAlertIcon(Canvas &canvas, int cx, int cy, const AlertState &alert) {
    if (alert.kind == AlertKind::SpeedDrop) {
        drawSpeedLimitSign(canvas, cx, cy, alert.valueKmh, assets::kSpeedSignAlert);
        return;
    }
    const auto *bitmap = alertBitmap(alert);
    if (bitmap && bitmap->pixels && bitmap->alpha) {
        canvas.colorBitmap(cx - bitmap->width / 2, cy - bitmap->height / 2, *bitmap);
        return;
    }
    constexpr int radius = 22;
    canvas.triangle(cx, cy - radius, cx - radius, cy + radius,
                    cx + radius, cy + radius, colors::Amber);
    canvas.fontText(cx - radius, cy - assets::kTextSmall.lineHeight / 2,
                    "!", assets::kTextSmall, colors::Amber, 2 * radius, true);
}

uint16_t bleSignalColor(const SystemStatusSnapshot &status) {
    if (!status.bleConnected) return colors::Muted;
    if (status.bleRssiDbm >= -60) return colors::Green;
    if (status.bleRssiDbm >= -75) return colors::Blue;
    if (status.bleRssiDbm >= -85) return colors::Amber;
    return colors::Red;
}
}  // namespace

esp_err_t HudRenderer::init() {
    buffer_ = static_cast<uint16_t *>(heap_caps_malloc(layout::MaxRegionPixels * sizeof(uint16_t),
                                                       MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!buffer_) {
        ESP_LOGE(kTag, "Unable to allocate %d-byte frame buffer",
                 layout::MaxRegionPixels * static_cast<int>(sizeof(uint16_t)));
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void HudRenderer::renderWaiting(Canvas &canvas, const HudState &state) {
    const bool portrait = canvas.width() == layout::Portrait.width;
    const char *status = "Chờ kết nối";
    const char *hint = portrait ? "Chọn WazeHUD" : "Chọn WazeHUD trong ứng dụng";
    uint16_t indicator = colors::Blue;
    if (state.connected) {
        if (state.signalStale) {
            status = "Mất dữ liệu";
            hint = portrait ? "Kiểm tra ứng dụng" : "Kiểm tra ứng dụng dẫn đường";
            indicator = colors::Amber;
        } else {
            status = "Chờ dữ liệu";
            hint = state.usbSerial ? "USB đã kết nối" : "Bluetooth đã kết nối";
            indicator = colors::Green;
        }
    }

    if (assets::kBootIcon.pixels && assets::kBootIcon.alpha) {
        const int iconX = portrait ? (canvas.width() - assets::kBootIcon.width) / 2 : 18;
        const int iconY = portrait ? 54 : (layout::Height - assets::kBootIcon.height) / 2;
        canvas.colorBitmap(iconX, iconY, assets::kBootIcon);
    }
    if (portrait) {
        const int width = canvas.width() - 2 * kSidePadding;
        const int statusX = (canvas.width() - canvas.fontTextWidth(status, assets::kTextMedium) - 14) / 2;
        canvas.fontText(kSidePadding, 164, "WazeHUD", assets::kTextLarge, colors::White, width, true);
        canvas.fillCircle(statusX + 4, 216, 4, indicator);
        canvas.fontText(statusX + 14, 205, status, assets::kTextMedium, colors::Foreground);
        canvas.fontText(kSidePadding, 238, hint, assets::kTextSmall, colors::Muted, width, true);
        return;
    }

    constexpr int textX = 130;
    constexpr int textWidth = layout::Width - textX - 12;
    constexpr int statusInset = 15;
    canvas.fontText(textX, 40, "WazeHUD", assets::kTextLarge, colors::White, textWidth);
    canvas.fillCircle(textX + 4, 88, 4, indicator);
    canvas.fontText(textX + statusInset, 77, status, assets::kTextMedium,
                    colors::Foreground, textWidth - statusInset);
    canvas.fontText(textX, 108, hint, assets::kTextSmall, colors::Muted, textWidth);
}

void HudRenderer::renderSystemStatus(Canvas &canvas, const SystemStatusSnapshot &systemStatus,
                                     const DeviceSettings &settings) {
    canvas.clear(colors::Black);
    const bool portrait = canvas.width() == layout::Portrait.width;
    const int labelWidth = portrait ? canvas.width() - 2 * kSidePadding : 160;
    canvas.fontText(0, portrait ? 24 : 7, "TRẠNG THÁI", assets::kTextMedium, colors::White, canvas.width(), true);

    constexpr int batteryWidth = 52;
    constexpr int batteryHeight = 27;
    const int batteryX = portrait ? (canvas.width() - batteryWidth - 5) / 2 : 25;
    const int batteryY = portrait ? 75 : 47;
    const uint16_t batteryColor = systemStatus.batteryPresent
        ? (systemStatus.batteryPercent <= 15 ? colors::Red
           : systemStatus.batteryPercent <= 35 ? colors::Amber : colors::Green)
        : colors::Muted;
    canvas.fillRect(batteryX, batteryY, batteryWidth, batteryHeight, batteryColor);
    canvas.fillRect(batteryX + 3, batteryY + 3, batteryWidth - 6, batteryHeight - 6, colors::Black);
    canvas.fillRect(batteryX + batteryWidth, batteryY + 8, 5, batteryHeight - 16, batteryColor);
    if (systemStatus.batteryPresent) {
        const int fillWidth = (batteryWidth - 10) * systemStatus.batteryPercent / 100;
        canvas.fillRect(batteryX + 5, batteryY + 5, fillWidth, batteryHeight - 10, batteryColor);
    } else {
        canvas.line(batteryX + 8, batteryY + 6, batteryX + batteryWidth - 8, batteryY + batteryHeight - 6, colors::Red, 3);
        canvas.line(batteryX + batteryWidth - 8, batteryY + 6, batteryX + 8, batteryY + batteryHeight - 6, colors::Red, 3);
    }
    char batteryText[24];
    if (systemStatus.batteryPresent)
        std::snprintf(batteryText, sizeof(batteryText), "PIN %u%%",
                      static_cast<unsigned>(systemStatus.batteryPercent));
    else
        std::snprintf(batteryText, sizeof(batteryText), "KHÔNG CÓ PIN");
    canvas.fontText(portrait ? kSidePadding : 95, portrait ? 117 : 49,
                    batteryText, assets::kTextMedium, batteryColor, portrait ? labelWidth : 215, portrait);

    constexpr int bluetoothX = 49;
    const int bluetoothTop = portrait ? 173 : 92;
    const int bluetoothBottom = bluetoothTop + 40;
    const uint16_t bluetoothColor = bleSignalColor(systemStatus);
    canvas.line(bluetoothX, bluetoothTop, bluetoothX, bluetoothBottom, bluetoothColor, 3);
    canvas.line(bluetoothX, bluetoothTop, bluetoothX + 13, bluetoothTop + 11, bluetoothColor, 3);
    canvas.line(bluetoothX + 13, bluetoothTop + 11, bluetoothX - 10, bluetoothTop + 30, bluetoothColor, 3);
    canvas.line(bluetoothX - 10, bluetoothTop + 9, bluetoothX + 13, bluetoothTop + 30, bluetoothColor, 3);
    canvas.line(bluetoothX + 13, bluetoothTop + 30, bluetoothX, bluetoothBottom, bluetoothColor, 3);

    int signalBars = 0;
    if (systemStatus.bleConnected) {
        signalBars = systemStatus.bleRssiDbm >= -55 ? 4 :
                     systemStatus.bleRssiDbm >= -67 ? 3 :
                     systemStatus.bleRssiDbm >= -78 ? 2 :
                     systemStatus.bleRssiDbm >= -90 ? 1 : 0;
    }
    constexpr int barBaseX = 95;
    for (int bar = 0; bar < 4; ++bar) {
        const int height = 10 + bar * 8;
        const uint16_t color = bar < signalBars ? bluetoothColor : colors::Muted;
        canvas.fillRect(barBaseX + bar * 11, bluetoothBottom - height, 6, height, color);
    }
    char rssiText[32];
    if (systemStatus.bleConnected)
        std::snprintf(rssiText, sizeof(rssiText), "BLE %d dBm", systemStatus.bleRssiDbm);
    else
        std::snprintf(rssiText, sizeof(rssiText), "CHƯA KẾT NỐI BLE");
    canvas.fontText(portrait ? kSidePadding : 150, portrait ? 231 : 102, rssiText,
                    portrait ? assets::kTextSmall : assets::kTextMedium, bluetoothColor, labelWidth, portrait);
}

void HudRenderer::renderAlertSide(Canvas &canvas, const AlertState &alert, int centerY) {
    drawAlertIcon(canvas, kContextIconX, centerY, alert);
    renderDistance(canvas, alert.distanceM, centerY);
}

void HudRenderer::renderManeuverSide(Canvas &canvas, Maneuver maneuver, int exit, int distanceM,
                                     const char *nextStreet, int arrowX) {
    const assets::AlphaMask *mask = maneuverAsset(maneuver);
    if (mask && mask->alpha) {
        canvas.alphaMask(arrowX - mask->width / 2, kManeuverArrowY - mask->height / 2,
                         *mask, colors::White);
        if (exit > 0) {
            char exitStr[16];
            std::snprintf(exitStr, sizeof(exitStr), "%d", std::clamp(exit, 0, 99));
            const int exitX = arrowX + 17;
            const int exitY = kManeuverArrowY + 20;
            canvas.fillCircle(exitX, exitY, 11, colors::Black);
            canvas.circle(exitX, exitY, 11, colors::White);
            canvas.fontText(exitX - 12, exitY - assets::kNumberSmall.lineHeight / 2,
                            exitStr, assets::kNumberSmall, colors::White, 24, true);
        }
    } else {
        drawTurnFallback(canvas, arrowX - 30, kManeuverArrowY - 30, maneuver);
    }
    drawManeuverDistance(canvas, distanceM);
    drawNextStreet(canvas, nextStreet);
}

void HudRenderer::renderSpeedSide(Canvas &canvas, int speedKmh, bool overspeed, bool compact) {
    const int speed = std::clamp(speedKmh, 0, 999);
    char speedStr[4];
    std::snprintf(speedStr, sizeof(speedStr), "%d", speed);
    const uint16_t color = overspeed ? colors::Red : colors::White;
    const int left = compact ? kSidePadding : kSpeedLeft;
    const int width = compact ? kContextWidth - 2 * kSidePadding : kSpeedWidth;
    const int baseline = compact ? 105 : 130;
    const auto &speedFont = speed >= 100 ? assets::kSpeedDigitsCompact : assets::kSpeedDigits;
    const auto &font = compact ? assets::kClockDigits : speedFont;
    const auto &unitFont = compact ? assets::kTextSmall : assets::kTextMedium;
    canvas.fontText(left, baseline - font.lineHeight, speedStr, font, color, width, true);
    canvas.fontText(left, baseline + 7, "km/h", unitFont, colors::Muted, width, true);
}

uint32_t HudRenderer::refreshIntervalMs() const {
    if (contextTransitionUs_ >= 0) return 32;
    if (overspeedSinceUs_ >= 0) return 80;
    return clockMinute_ >= 0 ? 1000 : 0;
}

void HudRenderer::renderPortrait(Canvas &canvas, const HudState &state, const DeviceSettings &settings,
                                 bool overspeed, bool borderVisible, int64_t clockMinute) {
    const int centerX = canvas.width() / 2;
    canvas.setTranslation(settings.offsetX + centerX - kSpeedCenterX, settings.offsetY);
    if (clockMinute >= 0) drawParkedClock(canvas, clockMinute);
    else renderSpeedSide(canvas, state.speedKmh, overspeed, false);
    canvas.setTranslation(settings.offsetX, settings.offsetY);
    if (borderVisible) drawOverspeedBorder(canvas);

    const AlertState alert = primaryAlert(state);
    const bool alertActive = hasAlert(alert);
    const bool hasLimit = state.speedLimitKmh > 0;
    const int contextX = centerX - kContextCenterX + settings.offsetX;
    if (!alertActive && hasManeuver(state)) {
        canvas.setTranslation(contextX, 153 + settings.offsetY);
        if (hasLimit) drawLimitsBesideTurn(canvas, state);
        renderManeuverSide(canvas, state.maneuver, state.roundaboutExit, state.maneuverDistanceM,
                           settings.showStreet ? state.nextStreet.data() : "",
                           hasLimit ? kManeuverArrowBesideLimitsX : kContextCenterX);
        return;
    }

    if (hasLimit) {
        const int signY = alertActive ? 205 : 235;
        if (isDualSpeedLimit(state)) {
            drawSpeedLimitSign(canvas, centerX - 34, signY, state.speedLimitKmh, assets::kSpeedSignCompact);
            drawSpeedLimitSign(canvas, centerX + 34, signY, state.minimumSpeedKmh, assets::kSpeedSignCompact, true);
        } else {
            const auto &style = alertActive ? assets::kSpeedSignCompact : assets::kSpeedSign;
            drawSpeedLimitSign(canvas, centerX, signY, state.speedLimitKmh, style);
        }
    }
    if (alertActive) {
        canvas.setTranslation(contextX, settings.offsetY);
        renderAlertSide(canvas, alert, hasLimit ? 265 : 230);
    }
}

void HudRenderer::drawPresetContext(Canvas &canvas, const PresetContext &context) {
    constexpr int centerY = layout::Height / 2;
    switch (context.kind) {
        case ContextKind::Alert:
            renderAlertSide(canvas, context.alert, centerY);
            break;
        case ContextKind::Maneuver:
            renderManeuverSide(canvas, context.maneuver, context.roundaboutExit,
                               context.maneuverDistanceM, context.nextStreet.data(), kContextCenterX);
            break;
        case ContextKind::Speed:
            renderSpeedSide(canvas, context.speedKmh, context.overspeed, true);
            break;
        case ContextKind::Empty:
            break;
    }
}

void HudRenderer::renderPresetContext(Canvas &canvas, const PresetContext &context,
                                      const DeviceSettings &settings) {
    const int64_t now = esp_timer_get_time();
    if (contextTransitionUs_ >= 0 && now - contextTransitionUs_ >= kContextTransitionDurationUs)
        contextTransitionUs_ = -1;
    if (contextReady_ && context.kind != currentContext_.kind) {
        // Prefer the more visible pane when a new event interrupts the transition.
        if (contextTransitionUs_ < 0 || now - contextTransitionUs_ >= kContextTransitionDurationUs / 3)
            outgoingContext_ = currentContext_;
        contextTransitionUs_ = outgoingContext_.kind == context.kind ? -1 : now;
    }
    currentContext_ = context;
    contextReady_ = true;
    if (contextTransitionUs_ < 0) {
        drawPresetContext(canvas, context);
        return;
    }

    constexpr int scale = 256;
    const int remaining = scale - static_cast<int>((now - contextTransitionUs_) * scale /
                                                    kContextTransitionDurationUs);
    const int incoming = scale - remaining * remaining / scale;
    const int direction = context.kind > outgoingContext_.kind ? 1 : -1;
    canvas.setOpacity((scale - incoming) * 255 / scale);
    canvas.setTranslation(settings.offsetX, settings.offsetY - direction * incoming * kContextSlidePixels / scale);
    drawPresetContext(canvas, outgoingContext_);

    canvas.setOpacity(incoming * 255 / scale);
    canvas.setTranslation(settings.offsetX, settings.offsetY + direction * (scale - incoming) * kContextSlidePixels / scale);
    drawPresetContext(canvas, context);
    canvas.setOpacity(255);
    canvas.setTranslation(settings.offsetX, settings.offsetY);
}

void HudRenderer::render(const HudState &state, const DeviceSettings &settings,
                         const SystemStatusSnapshot &systemStatus) {
    const bool liveHud = state.connected && state.hasProducerState && !state.signalStale &&
                         !systemStatus.visible;
    const bool largeLimit = settings.displayMode == DisplayMode::LargeSpeedLimit;
    const bool portrait = settings.displayMode == DisplayMode::Portrait;
    const Rect viewport = portrait ? layout::Portrait : layout::Full;
    const bool overspeed = liveHud && isOverspeed(state, settings);
    const int64_t clockMinute = liveHud ? parkedClockMinute(state) : -1;
    int64_t overspeedSince = -1;
    bool borderVisible = false;
    if (overspeed) {
        const int64_t now = esp_timer_get_time();
        overspeedSince = overspeedSinceUs_ >= 0 ? overspeedSinceUs_ : now;
        borderVisible = (now - overspeedSince) / kOverspeedHalfPeriodUs % 2 == 0;
    }

    const bool changed = firstFrame_ || contextTransitionUs_ >= 0 ||
        borderVisible != overspeedBorderVisible_ ||
        clockMinute != clockMinute_ ||
        state.connected != previous_.connected ||
        state.usbSerial != previous_.usbSerial ||
        state.hasProducerState != previous_.hasProducerState ||
        state.signalStale != previous_.signalStale ||
        state.speedKmh != previous_.speedKmh ||
        state.speedLimitKmh != previous_.speedLimitKmh ||
        state.hasMinimumSpeed != previous_.hasMinimumSpeed ||
        state.minimumSpeedKmh != previous_.minimumSpeedKmh ||
        !(state.nearestAlert == previous_.nearestAlert) ||
        state.noPassingZone != previous_.noPassingZone ||
        state.noPassingRemainingM != previous_.noPassingRemainingM ||
        state.maneuver != previous_.maneuver ||
        state.maneuverDistanceM != previous_.maneuverDistanceM ||
        state.nextStreet != previous_.nextStreet ||
        state.roundaboutExit != previous_.roundaboutExit ||
        state.navigationActive != previous_.navigationActive ||
        systemStatus.visible != previousSystemStatus_.visible ||
        settings.displayMode != previousSettings_.displayMode ||
        settings.showStreet != previousSettings_.showStreet ||
        settings.overspeedOffsetKmh != previousSettings_.overspeedOffsetKmh ||
        settings.offsetX != previousSettings_.offsetX ||
        settings.offsetY != previousSettings_.offsetY ||
        settings.revision != previousSettings_.revision;

    if (!changed) return;

    if (firstFrame_ || settings.revision != previousSettings_.revision ||
        portrait != (previousSettings_.displayMode == DisplayMode::Portrait)) {
        auto &display = DisplayDriver::instance();
        if (display.setBrightness(settings.brightness) != ESP_OK) {
            ESP_LOGE(kTag, "Failed to apply brightness");
            return;
        }
        if (display.setOrientation(settings.mirrorHud, settings.rotateDisplay, portrait) != ESP_OK) {
            ESP_LOGE(kTag, "Failed to apply orientation");
            return;
        }
    }

    firstFrame_ = false;
    previous_ = state;
    previousSettings_ = settings;
    previousSystemStatus_ = systemStatus;
    overspeedSinceUs_ = overspeedSince;
    overspeedBorderVisible_ = borderVisible;
    clockMinute_ = clockMinute;
    if (!liveHud || !largeLimit) {
        contextTransitionUs_ = -1;
        contextReady_ = false;
    }

    Canvas canvas(buffer_, viewport.width, viewport.height);
    canvas.clear(colors::Black);
    canvas.setTranslation(settings.offsetX, settings.offsetY);

    if (systemStatus.visible) {
        renderSystemStatus(canvas, systemStatus, settings);
        DisplayDriver::instance().drawRegion(viewport, buffer_);
        return;
    }

    if (!state.connected || !state.hasProducerState) {
        renderWaiting(canvas, state);
        DisplayDriver::instance().drawRegion(viewport, buffer_);
        return;
    }

    if (portrait) {
        renderPortrait(canvas, state, settings, overspeed, borderVisible, clockMinute);
        DisplayDriver::instance().drawRegion(viewport, buffer_);
        return;
    }

    const AlertState alert = primaryAlert(state);
    const bool alertActive = hasAlert(alert);
    const bool maneuverActive = hasManeuver(state);
    const bool hasLimit = state.speedLimitKmh > 0;
    const bool dualLimit = isDualSpeedLimit(state);
    const bool eventActive = alertActive || maneuverActive;
    const bool showLimitsBesideTurn = !largeLimit && hasLimit && !alertActive && maneuverActive;
    const char *nextStreet = settings.showStreet ? state.nextStreet.data() : "";
    constexpr int midY = layout::Height / 2;
    if (clockMinute >= 0) drawParkedClock(canvas, clockMinute);
    else if (!largeLimit) renderSpeedSide(canvas, state.speedKmh, overspeed, false);
    if (borderVisible) drawOverspeedBorder(canvas);

    if (showLimitsBesideTurn) {
        drawLimitsBesideTurn(canvas, state);
    } else if (hasLimit || (largeLimit && clockMinute < 0)) {
        const int signX = largeLimit ? kSpeedCenterX : kContextCenterX;
        const bool stackEvent = !largeLimit && eventActive;
        const int signY = stackEvent ? (dualLimit ? 48 : 52) : midY;
        if (dualLimit) {
            constexpr int separation = 34;
            drawSpeedLimitSign(canvas, signX - separation, signY,
                                 state.speedLimitKmh, assets::kSpeedSignCompact);
            drawSpeedLimitSign(canvas, signX + separation, signY,
                                 state.minimumSpeedKmh, assets::kSpeedSignCompact, true);
        } else {
            const auto &style = largeLimit ? assets::kSpeedSignFocus : assets::kSpeedSign;
            drawSpeedLimitSign(canvas, signX, signY, state.speedLimitKmh, style);
        }
    }

    const int eventY = hasLimit ? (dualLimit ? 122 : 130) : midY;
    if (largeLimit && liveHud) {
        PresetContext context{};
        if (alertActive) {
            context.kind = ContextKind::Alert;
            context.alert = alert;
        } else if (maneuverActive) {
            context.kind = ContextKind::Maneuver;
            context.maneuver = state.maneuver;
            context.roundaboutExit = state.roundaboutExit;
            context.maneuverDistanceM = state.maneuverDistanceM;
            if (settings.showStreet) context.nextStreet = state.nextStreet;
        } else if (clockMinute < 0) {
            context.kind = ContextKind::Speed;
            context.speedKmh = state.speedKmh;
            context.overspeed = overspeed;
        }
        renderPresetContext(canvas, context, settings);
    } else if (alertActive) {
        renderAlertSide(canvas, alert, eventY);
    } else if (maneuverActive) {
        renderManeuverSide(canvas, state.maneuver, state.roundaboutExit,
                           state.maneuverDistanceM, nextStreet,
                           showLimitsBesideTurn ? kManeuverArrowBesideLimitsX : kContextCenterX);
    }

    DisplayDriver::instance().drawRegion(viewport, buffer_);
}

}  // namespace waze_hud
