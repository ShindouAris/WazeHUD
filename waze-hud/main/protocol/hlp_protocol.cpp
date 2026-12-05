#include "protocol/hlp_protocol.h"

#include "bluetooth/ble_transport.h"
#include "config/device_config.h"
#include "cJSON.h"
#include "driver/usb_serial_jtag.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "state/hud_state_store.h"
#include <cstdio>
#include <cstring>

namespace waze_hud {
namespace {
#ifndef WAZE_HUD_FIRMWARE_VERSION
#define WAZE_HUD_FIRMWARE_VERSION "development"
#endif
constexpr char kTag[] = "HLP";
constexpr TickType_t kStaleTimeout = pdMS_TO_TICKS(3000);
}

HlpProtocol &HlpProtocol::instance() {
    static HlpProtocol protocol;
    return protocol;
}

esp_err_t HlpProtocol::start() {
    hlp_receiver_init(&receiver_, frameEntry, this);
    hlp_receiver_init(&usbReceiver_, usbFrameEntry, this);
#if CONFIG_WAZE_HUD_USB_SERIAL
    usb_serial_jtag_driver_config_t config{};
    config.tx_buffer_size = 2048;
    config.rx_buffer_size = 2048;
    const esp_err_t usbResult = usb_serial_jtag_driver_install(&config);
    usbReady_ = usbResult == ESP_OK;
    if (!usbReady_) ESP_LOGW(kTag, "USB Serial/JTAG unavailable: %s", esp_err_to_name(usbResult));
#endif
    const BaseType_t result = xTaskCreate(taskEntry, "hlp_protocol", 7168, this, 6, nullptr);
    ESP_RETURN_ON_FALSE(result == pdPASS, ESP_ERR_NO_MEM, kTag, "Protocol task allocation failed");
    return ESP_OK;
}

void HlpProtocol::taskEntry(void *context) {
    static_cast<HlpProtocol *>(context)->run();
    vTaskDelete(nullptr);
}

void HlpProtocol::frameEntry(const char *line, size_t length, void *context) {
    static_cast<HlpProtocol *>(context)->handleFrame(Link::Ble, line, length);
}

void HlpProtocol::usbFrameEntry(const char *line, size_t length, void *context) {
    static_cast<HlpProtocol *>(context)->handleFrame(Link::Usb, line, length);
}

void HlpProtocol::sendEntry(const char *line, void *context) {
    const auto link = static_cast<HlpProtocol *>(context)->link_;
    if (link == Link::Usb) {
        const size_t length = std::strlen(line);
        if (length > HLP_MAX_PAYLOAD) {
            ESP_LOGW(kTag, "USB HLP TX frame too large");
            return;
        }
        char frame[HLP_MAX_FRAME];
        std::memcpy(frame, line, length);
        frame[length] = '\n';
        const int written = usb_serial_jtag_write_bytes(frame, length + 1, pdMS_TO_TICKS(30));
        if (written != static_cast<int>(length + 1))
            ESP_LOGW(kTag, "USB HLP transmit timed out");
        return;
    }
    if (link != Link::Ble) return;
    const esp_err_t result = BleTransport::instance().sendLine(line);
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE)
        ESP_LOGW(kTag, "HLP transmit failed: %s", esp_err_to_name(result));
}

void HlpProtocol::beginSession(Link link) {
    if (link_ == Link::Usb || link == Link::Usb) DeviceConfig::instance().resetSession();
    link_ = link;
    decoder_.resetSession();
    lastPeerActivity_ = xTaskGetTickCount();
    HudState state{};
    state.connected = link != Link::None;
    state.usbSerial = link == Link::Usb;
    HudStateStore::instance().publish(state);
}

void HlpProtocol::run() {
    BleEvent event;
    uint8_t usbChunk[HLP_MAX_FRAME];
    TickType_t lastUsbRead = 0;
    const TickType_t pollInterval = pdMS_TO_TICKS(usbReady_ ? 20 : 100);
    for (;;) {
        if (BleTransport::instance().receive(event, pollInterval)) {
            switch (event.kind) {
                case BleEventKind::Connected:
                    hlp_receiver_init(&receiver_, frameEntry, this);
                    hlp_receiver_init(&usbReceiver_, usbFrameEntry, this);
                    lastOversized_ = lastMalformedUtf8_ = 0;
                    beginSession(Link::Ble);
                    break;
                case BleEventKind::Disconnected:
                    if (link_ == Link::Ble) beginSession(Link::None);
                    break;
                case BleEventKind::NotificationsEnabled:
                    if (link_ == Link::Ble) {
                        // Allow Android to raise its ATT MTU before sending the declaration.
                        vTaskDelay(pdMS_TO_TICKS(150));
                        sendDeviceDeclaration();
                    }
                    break;
                case BleEventKind::Data:
                    if (link_ != Link::Ble) break;
                    hlp_receiver_feed(&receiver_, event.bytes, event.length);
                    if (receiver_.oversized != lastOversized_) {
                        lastOversized_ = receiver_.oversized;
                        ESP_LOGW(kTag, "Dropped oversized HLP frame (total=%lu)", static_cast<unsigned long>(lastOversized_));
                    }
                    if (receiver_.malformed_utf8 != lastMalformedUtf8_) {
                        lastMalformedUtf8_ = receiver_.malformed_utf8;
                        ESP_LOGW(kTag, "Dropped malformed UTF-8 frame (total=%lu)", static_cast<unsigned long>(lastMalformedUtf8_));
                    }
                    break;
            }
        }
        const TickType_t now = xTaskGetTickCount();
        if (link_ == Link::Usb && now - lastPeerActivity_ >= kStaleTimeout) {
            beginSession(Link::None);
            hlp_receiver_init(&usbReceiver_, usbFrameEntry, this);
        }
        if (usbReady_) {
            if ((usbReceiver_.length || usbReceiver_.overflow) && now - lastUsbRead >= kStaleTimeout)
                hlp_receiver_init(&usbReceiver_, usbFrameEntry, this);
            const int count = usb_serial_jtag_read_bytes(usbChunk, sizeof(usbChunk), 0);
            if (count > 0 && link_ != Link::Ble && !BleTransport::instance().connected()) {
                lastUsbRead = now;
                hlp_receiver_feed(&usbReceiver_, usbChunk, static_cast<size_t>(count));
            }
        }

        HudState current = HudStateStore::instance().snapshot();
        const TickType_t lastUpdate = link_ == Link::Usb ? lastStateUpdate_ : lastPeerActivity_;
        if (current.hasProducerState && xTaskGetTickCount() - lastUpdate > kStaleTimeout) {
            current.hasProducerState = false;
            current.signalStale = true;
            HudStateStore::instance().publish(current);
            ESP_LOGW(kTag, "HLP stream stale for 3 seconds");
        }
    }
}

void HlpProtocol::handleFrame(Link source, const char *line, size_t length) {
    if (length == 0) return;
    cJSON *root = cJSON_ParseWithLength(line, length);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        ++malformedJson_;
        ESP_LOGW(kTag, "Dropped malformed JSON frame (total=%lu)", static_cast<unsigned long>(malformedJson_));
        return;
    }
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(root, "v");
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "t");
    if (!cJSON_IsNumber(version) || version->valuedouble != 1.0 || !cJSON_IsString(type)) {
        ESP_LOGW(kTag, "Ignoring invalid/unsupported HLP envelope");
        cJSON_Delete(root);
        return;
    }

    const bool ping = std::strcmp(type->valuestring, "ping") == 0;
    const bool hi = std::strcmp(type->valuestring, "hi") == 0;
    if (source == Link::Usb) {
        const bool probe = std::strcmp(type->valuestring, "probe") == 0;
        if (probe || (link_ == Link::None && (ping || hi))) {
            beginSession(Link::Usb);
            sendDeviceDeclaration();
        }
        if (probe || link_ != Link::Usb) {
            cJSON_Delete(root);
            return;
        }
    }
    lastPeerActivity_ = xTaskGetTickCount();

    // Heartbeat takes precedence over all configuration, decoding, and UI work.
    if (ping) {
        sendEntry("{\"v\":1,\"t\":\"pong\"}", this);
        cJSON_Delete(root);
        return;
    }

    if (std::strcmp(type->valuestring, "error") == 0) {
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
        const cJSON *detail = cJSON_GetObjectItemCaseSensitive(root, "detail");
        ESP_LOGE(kTag, "Peer protocol error: code=%s detail=%s",
                 cJSON_IsString(code) ? code->valuestring : "(missing)",
                 cJSON_IsString(detail) ? detail->valuestring : "(missing)");
        cJSON_Delete(root);
        return;
    }

    HudState state = HudStateStore::instance().snapshot();
    bool changed = false;
    if (hi) {
        const cJSON *app = cJSON_GetObjectItemCaseSensitive(root, "app");
        const cJSON *appVersion = cJSON_GetObjectItemCaseSensitive(root, "appv");
        const cJSON *rate = cJSON_GetObjectItemCaseSensitive(root, "rate");
        ESP_LOGI(kTag, "Received hi: app=%s appv=%s rate=%d",
                 cJSON_IsString(app) ? app->valuestring : "(missing)",
                 cJSON_IsString(appVersion) ? appVersion->valuestring : "(missing)",
                 cJSON_IsNumber(rate) ? rate->valueint : -1);
        changed = decoder_.handleHi(root, state);
        (void)DeviceConfig::instance().handleMessage(root, sendEntry, this);
    } else if (std::strcmp(type->valuestring, "s") == 0) {
        changed = decoder_.decodeState(root, state);
        if (changed) {
            lastStateUpdate_ = xTaskGetTickCount();
            if ((++stateUpdates_ % 100U) == 0)
                ESP_LOGI(kTag, "Applied %lu state snapshots", static_cast<unsigned long>(stateUpdates_));
        }
    } else if (std::strcmp(type->valuestring, "bye") == 0) {
        const cJSON *reason = cJSON_GetObjectItemCaseSensitive(root, "reason");
        ESP_LOGW(kTag, "Peer sent bye: reason=%s",
                 cJSON_IsString(reason) ? reason->valuestring : "(not supplied)");
        if (source == Link::Usb) beginSession(Link::None);
        else {
            state.hasProducerState = false;
            changed = true;
        }
    } else {
        (void)DeviceConfig::instance().handleMessage(root, sendEntry, this);
    }
    if (changed) {
        state.usbSerial = source == Link::Usb;
        HudStateStore::instance().publish(state);
    }
    cJSON_Delete(root);
}

void HlpProtocol::sendDeviceDeclaration() {
    constexpr char declaration[] =
        "{\"v\":1,\"t\":\"dev\",\"name\":\"LILYGO T-Display-S3\",\"fw\":\""
        WAZE_HUD_FIRMWARE_VERSION "\","
        "\"proto\":[1],\"disp\":{\"w\":320,\"h\":170,\"color\":1},"
        "\"can\":[\"speed\",\"limit\",\"turn\",\"lanes\",\"street\",\"eta\",\"avgzone\",\"alerts\"],"
        "\"want\":{\"rate\":4,\"fields\":[\"nav\",\"spd\",\"lim\",\"min\",\"over\",\"trn\",\"trn2\","
        "\"dst\",\"exit\",\"lan\",\"st\",\"st2\",\"eta\",\"rmin\",\"rm\",\"rkm\",\"avg\",\"avgL\",\"avgR\","
        "\"avgP\",\"alr\",\"alrD\",\"alrV\",\"alrS\",\"alrM\",\"alrs\"]},\"transport\":\"%s\"}";
    static_assert(sizeof(declaration) + sizeof("ble") - sizeof("%s") <= HLP_MAX_FRAME,
                  "dev declaration exceeds HLP frame limit");
    char frame[HLP_MAX_FRAME];
    std::snprintf(frame, sizeof(frame), declaration, link_ == Link::Usb ? "usb" : "ble");
    sendEntry(frame, this);
    ESP_LOGI(kTag, "Sent HLP dev declaration requesting 4 Hz");
}

}  // namespace waze_hud
