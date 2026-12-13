#pragma once

#include "esp_camera.h"

esp_err_t mount_face_storage();
void start_face_console();
void process_face_command(const camera_fb_t *frame);
