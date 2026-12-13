#include "board.hpp"

#include <cinttypes>

#include "esp_flash.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_system.h"

namespace {
constexpr auto tag = "board";
constexpr uint32_t mib = 1024 * 1024;
}

bool check_board_memory()
{
    uint32_t flash_bytes = 0;
    const auto err = esp_flash_get_physical_size(nullptr, &flash_bytes);
    if (err != ESP_OK) {
        ESP_LOGE(tag, "Physical Flash probe failed: %s", esp_err_to_name(err));
    }

    const size_t psram_bytes = esp_psram_is_initialized() ? esp_psram_get_size() : 0;
    const bool passed = err == ESP_OK && flash_bytes == 16 * mib && psram_bytes == 8 * mib;
    ESP_LOGI(tag, "ESP32-S3 / ESP-IDF %s / reset_reason=%d", esp_get_idf_version(),
             static_cast<int>(esp_reset_reason()));
    ESP_LOGI(tag, "STEP1 %s Flash=%" PRIu32 " bytes PSRAM=%zu bytes", passed ? "PASS" : "FAIL",
             flash_bytes, psram_bytes);
    return passed;
}
