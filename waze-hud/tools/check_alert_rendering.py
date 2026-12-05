"""Source regression guard; run: python tools/check_alert_rendering.py.

Checks rendering dispatch, not pixels or hardware. Firmware build remains required.
"""
from pathlib import Path

source = (Path(__file__).resolve().parents[1] / "main/display/hud_renderer.cpp").read_text(encoding="utf-8")


def body(signature):
    start = source.index("{", source.index(signature))
    depth = 1
    end = start + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start + 1:end - 1]


# Every speed-drop value uses the same sign renderer before bitmap lookup.
assert "alert.valueKmh" in source, "SpeedDrop value lost: generic hazard replaces speed sign"
selection = body("alertBitmap(")
assert "AlertKind::SpeedDrop" not in selection
assert "kSpeedLimitAssets" not in selection
icon = body("drawAlertIcon(")
assert "AlertKind::SpeedDrop" in icon and "alert.valueKmh" in icon
sign_call = "drawSpeedLimitSign(canvas, cx, cy, alert.valueKmh, assets::kSpeedSignAlert)"
assert icon.index(sign_call) < icon.index("alertBitmap(alert)")
sign = body("void drawSpeedLimitSign(")
assert "drawDisc(style.rim, colors::White)" in sign
assert "canvas.fontText(" in sign and "style.digits" in sign
assert "bitmap->pixels && bitmap->alpha" in icon
alert_side = body("void HudRenderer::renderAlertSide(")
assert "drawAlertIcon(" in alert_side
assert "renderDistance(canvas, alert.distanceM, centerY)" in alert_side
print("PASS: all SpeedDrop values share the current speed-sign style")

assert "state.noPassingRemainingM" in source, "Active no-passing avgL distance ignored"
primary = body("primaryAlert(")
assert "if (state.noPassingZone)" in primary
assert "alert.kind = AlertKind::NoPassing" in primary
assert "alert.distanceM = state.noPassingRemainingM" in primary
assert "return state.nearestAlert" in primary
render = body("void HudRenderer::render(const HudState")
assert "state.noPassingZone != previous_.noPassingZone" in render
assert "state.noPassingRemainingM != previous_.noPassingRemainingM" in render
assert "const AlertState alert = primaryAlert(state)" in render
assert "renderAlertSide(canvas, alert, eventY)" in render
assert "state.nearestAlert" not in render[render.index("const AlertState alert"):]
assert "distanceM" not in body("bool hasAlert("), "Alert visibility must not filter distance"
print("PASS: active no-passing priority, avgL redraw, no distance filter")

for turn in ("SlightLeft", "SlightRight", "SharpLeft", "SharpRight"):
    assert f"case Maneuver::{turn}:" in source, f"{turn} has no primitive arrow"
arrows = body("drawTurnFallback(")
assert "canvas.line(" in arrows and "arrowHead(" in arrows
side = body("void HudRenderer::renderManeuverSide(")
assert "drawTurnFallback(" in side
assert "renderManeuverSide(canvas, state.maneuver, state.roundaboutExit," in render
print("PASS: slight/sharp left/right primitive arrows")
