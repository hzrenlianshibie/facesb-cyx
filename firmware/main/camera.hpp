#pragma once

#include <cstdint>

#include "esp_camera.h"

bool start_camera(pixformat_t pixel_format = PIXFORMAT_JPEG);

class CameraWatch {
public:
    CameraWatch();
    bool record(const camera_fb_t *frame);

private:
    int64_t last_report_us_;
    int64_t continuous_since_us_;
    uint32_t frames_ = 0;
    uint32_t errors_ = 0;
    uint32_t last_report_frames_ = 0;
    bool stability_reported_ = false;
};
