#pragma once

#include "committed_feedback.hpp"
#include "terminal_diagnostics.hpp"

#include <array>
#include <atomic>

#include "driver/rmt_tx.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

namespace attendance {

class CameraFeedbackOutputs final : public CheckInOutputs {
public:
    void start();
    void pulse_green() override;
    void say(std::string_view phrase) override;
    OutputState light_state() const { return light_state_.load(std::memory_order_relaxed); }
    OutputState voice_state() const { return voice_state_.load(std::memory_order_relaxed); }

private:
    static void light(void *context);
    static void speak(void *context);
    bool set_green(std::uint8_t brightness);

    rmt_channel_handle_t channel_ = nullptr;
    rmt_encoder_handle_t encoder_ = nullptr;
    std::array<rmt_symbol_word_t, 25> symbols_{};
    TaskHandle_t light_task_ = nullptr;
    QueueHandle_t speech_ = nullptr;
    bool light_ready_ = false;
    std::atomic<OutputState> light_state_{OutputState::starting};
    std::atomic<OutputState> voice_state_{OutputState::starting};
};

} // namespace attendance
