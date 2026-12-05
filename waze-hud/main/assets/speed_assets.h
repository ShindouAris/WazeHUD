#pragma once

#include "assets/generated_assets.h"

namespace waze_hud::assets {

struct SpeedSignStyle {
    AlphaMask rim;
    AlphaMask face;
    AlphaMask center;
    const BitmapFont &digits;
};

extern const BitmapFont kSpeedDigits;
extern const BitmapFont kSpeedDigitsCompact;
extern const BitmapFont kClockDigits;
extern const BitmapFont kManeuverDigits;
extern const SpeedSignStyle kSpeedSign;
extern const SpeedSignStyle kSpeedSignCompact;
extern const SpeedSignStyle kSpeedSignAlert;
extern const SpeedSignStyle kSpeedSignFocus;
extern const SpeedSignStyle kSpeedSignManeuver;

}  // namespace waze_hud::assets
