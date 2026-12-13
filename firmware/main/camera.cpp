#include "camera.hpp"

#include <cinttypes>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

namespace {
constexpr auto tag = "camera_check";
constexpr int64_t us_per_second = 1'000'000;
constexpr int64_t report_interval_us = 30 * us_per_second;
constexpr int64_t stability_test_us = 30 * 60 * us_per_second;
}

bool start_camera(pixformat_t pixel_format)
{
    // GOOUUU ESP32-S3-CAM V1.5 uses the same camera pinout as ESP32-S3-EYE.
    camera_config_t config{};
    config.pin_pwdn = -1;
    config.pin_reset = -1;
    config.pin_xclk = 15;
    config.pin_sccb_sda = 4;
    config.pin_sccb_scl = 5;
    config.pin_d7 = 16;
    config.pin_d6 = 17;
    config.pin_d5 = 18;
    config.pin_d4 = 12;
    config.pin_d3 = 10;
    config.pin_d2 = 8;
    config.pin_d1 = 9;
    config.pin_d0 = 11;
    config.pin_vsync = 6;
    config.pin_href = 7;
    config.pin_pclk = 13;
    config.xclk_freq_hz = pixel_format == PIXFORMAT_RGB565 ? 10'000'000 : 20'000'000;
    config.ledc_timer = LEDC_TIMER_0;
    config.ledc_channel = LEDC_CHANNEL_0;
    config.pixel_format = pixel_format;
    config.frame_size = FRAMESIZE_QVGA;
    config.jpeg_quality = 12;
    config.fb_count = pixel_format == PIXFORMAT_RGB565 ? 3 : 2;
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.grab_mode = CAMERA_GRAB_LATEST;

    const auto err = esp_camera_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(tag, "STEP2 FAIL camera init: %s (0x%x)", esp_err_to_name(err), err);
        return false;
    }

    auto *sensor = esp_camera_sensor_get();
    auto *info = sensor ? esp_camera_sensor_get_info(&sensor->id) : nullptr;
    if (!info) {
        ESP_LOGE(tag, "STEP2 FAIL no camera sensor model reported");
        esp_camera_deinit();
        return false;
    }

    ESP_LOGI(tag, "STEP2 READY sensor=%s PID=0x%04x resolution=320x240 format=%s",
             info->name, sensor->id.PID, pixel_format == PIXFORMAT_RGB565 ? "RGB565" : "JPEG");
    return true;
}

CameraWatch::CameraWatch()
    : last_report_us_(esp_timer_get_time()), continuous_since_us_(last_report_us_)
{
}

bool CameraWatch::record(const camera_fb_t *frame)
{
    const bool valid = frame && frame->buf && frame->len > 4 && frame->width == 320 &&
                       frame->height == 240 && frame->format == PIXFORMAT_JPEG &&
                       frame->buf[0] == 0xff && frame->buf[1] == 0xd8;
    if (valid) {
        if (++frames_ == 1) {
            ESP_LOGI(tag, "STEP2 STREAM_STARTED bytes=%zu", frame->len);
        }
    } else if (++errors_ == 1) {
        ESP_LOGW(tag, "STEP2 first missed or invalid frame");
    }

    const int64_t now = esp_timer_get_time();
    if (now - last_report_us_ >= report_interval_us) {
        const uint32_t window_frames = frames_ - last_report_frames_;
        if (window_frames == 0) {
            continuous_since_us_ = now;
            stability_reported_ = false;
            ESP_LOGE(tag, "STEP2 STALLED no valid frames in the last report interval");
        }
        const int64_t continuous_us = now - continuous_since_us_;
        ESP_LOGI(tag, "STEP2 STATUS uptime_s=%" PRId64 " continuous_s=%" PRId64
                      " frames=%" PRIu32 " window_frames=%" PRIu32 " errors=%" PRIu32
                      " min_internal=%zu min_psram=%zu",
                 now / us_per_second, continuous_us / us_per_second, frames_, window_frames,
                 errors_, heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
        if (!stability_reported_ && continuous_us >= stability_test_us) {
            ESP_LOGI(tag, "STEP2 PASS_30MIN frames=%" PRIu32 " errors=%" PRIu32, frames_, errors_);
            stability_reported_ = true;
        }
        last_report_us_ = now;
        last_report_frames_ = frames_;
    }
    return valid;
}
