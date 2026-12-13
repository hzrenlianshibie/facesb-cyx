#include "camera_feedback_idf.hpp"
#include "voice_test.hpp"

#include <cstring>

#include "esp_log.h"

namespace attendance {
namespace {
constexpr auto tag = "attendance-feedback";
constexpr auto pulse_ms = 300;
constexpr std::uint8_t green_brightness = 12;
using Speech = std::array<char, MemberRoster::max_text_bytes + sizeof("打卡成功")>;
}

void CameraFeedbackOutputs::start()
{
    rmt_tx_channel_config_t config{};
    config.clk_src = RMT_CLK_SRC_DEFAULT;
    config.gpio_num = GPIO_NUM_48;
    config.resolution_hz = 10'000'000;
    config.mem_block_symbols = 64;
    config.trans_queue_depth = 1;
    rmt_copy_encoder_config_t encoder_config{};
    light_ready_ = rmt_new_tx_channel(&config, &channel_) == ESP_OK
        && rmt_new_copy_encoder(&encoder_config, &encoder_) == ESP_OK && rmt_enable(channel_) == ESP_OK;
    if (!light_ready_ || !set_green(0)
        || xTaskCreate(light, "attendance_light", 3072, this, 3, &light_task_) != pdPASS) {
        light_state_ = OutputState::unavailable;
        ESP_LOGW(tag, "CAM_TRIAL LED_UNAVAILABLE");
    } else {
        light_state_ = OutputState::ready;
    }

    speech_ = xQueueCreate(4, sizeof(Speech));
    const auto voice_ready = prepare_voice_playback();
    if (voice_ready != ESP_OK) {
        ESP_LOGW(tag, "CAM_TRIAL VOICE_PREPARE_FAILED %s", esp_err_to_name(voice_ready));
    }
    if (!speech_) {
        voice_state_ = OutputState::unavailable;
        ESP_LOGW(tag, "CAM_TRIAL VOICE_QUEUE_UNAVAILABLE");
    } else if (voice_ready != ESP_OK || xTaskCreate(speak, "attendance_voice", 8 * 1024, this, 3, nullptr) != pdPASS) {
        vQueueDelete(speech_);
        speech_ = nullptr;
        voice_state_ = OutputState::unavailable;
        ESP_LOGW(tag, "CAM_TRIAL VOICE_TASK_UNAVAILABLE");
    } else {
        voice_state_ = OutputState::ready;
    }
}

bool CameraFeedbackOutputs::set_green(std::uint8_t brightness)
{
    if (!light_ready_) {
        return false;
    }
    for (unsigned i = 0; i < 24; ++i) {
        const bool one = i < 8 && ((brightness >> (7 - i)) & 1) != 0; // WS2812 sends GRB, most significant bit first.
        auto &symbol = symbols_[i];
        symbol.level0 = 1;
        symbol.duration0 = one ? 9 : 3;
        symbol.level1 = 0;
        symbol.duration1 = one ? 3 : 9;
    }
    auto &reset = symbols_.back();
    reset.level0 = 0;
    reset.duration0 = 400;
    reset.level1 = 0;
    reset.duration1 = 400;
    const rmt_transmit_config_t config{};
    // The symbols stay in this object even on a transmit timeout.
    light_ready_ = rmt_transmit(channel_, encoder_, symbols_.data(), sizeof(symbols_), &config) == ESP_OK
        && rmt_tx_wait_all_done(channel_, 30) == ESP_OK;
    return light_ready_;
}

void CameraFeedbackOutputs::pulse_green()
{
    if (light_task_) {
        xTaskNotifyGive(light_task_);
    }
}

void CameraFeedbackOutputs::light(void *context)
{
    auto &outputs = *static_cast<CameraFeedbackOutputs *>(context);
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!outputs.set_green(green_brightness)) {
            outputs.light_state_ = OutputState::failed;
            ESP_LOGW(tag, "CAM_TRIAL LED_FAILED");
            continue;
        }
        ESP_LOGI(tag, "CAM_TRIAL LED_SENT");
        outputs.light_state_ = OutputState::active;
        while (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(pulse_ms)) != 0) {
            // A new committed check-in extends the pulse, independently of HTTP and speech.
        }
        outputs.light_state_ = outputs.set_green(0) ? OutputState::sent : OutputState::failed;
    }
}

void CameraFeedbackOutputs::say(std::string_view phrase)
{
    Speech request{};
    if (!speech_ || phrase.empty() || phrase.size() >= request.size()) {
        voice_state_ = OutputState::unavailable;
        ESP_LOGW(tag, "CAM_TRIAL VOICE_UNAVAILABLE");
        return;
    }
    std::memcpy(request.data(), phrase.data(), phrase.size());
    if (xQueueSend(speech_, &request, 0) != pdTRUE) {
        voice_state_ = OutputState::queue_full;
        ESP_LOGW(tag, "CAM_TRIAL VOICE_QUEUE_FULL");
    }
}

void CameraFeedbackOutputs::speak(void *context)
{
    auto &outputs = *static_cast<CameraFeedbackOutputs *>(context);
    for (;;) {
        Speech request{};
        if (xQueueReceive(outputs.speech_, &request, portMAX_DELAY) == pdTRUE) {
            std::size_t samples = 0;
            outputs.voice_state_ = OutputState::active;
            const auto played = play_voice_phrase(request.data(), samples);
            if (played == ESP_OK) {
                outputs.voice_state_ = OutputState::sent;
                ESP_LOGI(tag, "CAM_TRIAL VOICE_PCM_SENT samples=%zu", samples);
            } else {
                outputs.voice_state_ = OutputState::failed;
                ESP_LOGW(tag, "CAM_TRIAL VOICE_FAILED %s", esp_err_to_name(played));
            }
        }
    }
}

} // namespace attendance
