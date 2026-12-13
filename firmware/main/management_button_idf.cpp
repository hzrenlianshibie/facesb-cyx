#include "management_button_idf.hpp"
#include "management_button.hpp"

#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/task.h"

namespace attendance {

bool BootManagementButton::start()
{
    gpio_config_t config{};
    config.pin_bit_mask = 1ULL << GPIO_NUM_0;
    config.mode = GPIO_MODE_INPUT;
    config.pull_up_en = GPIO_PULLUP_ENABLE;
    if (gpio_config(&config) != ESP_OK) {
        return false;
    }
    toggles_ = xQueueCreate(2, sizeof(bool));
    if (!toggles_) {
        return false;
    }
    if (xTaskCreate(sample, "management_key", 2048, this, 2, nullptr) != pdPASS) {
        vQueueDelete(toggles_);
        toggles_ = nullptr;
        return false;
    }
    return true;
}

bool BootManagementButton::take_toggle()
{
    bool value = false;
    return toggles_ && xQueueReceive(toggles_, &value, 0) == pdTRUE;
}

void BootManagementButton::sample(void *context)
{
    auto &button = *static_cast<BootManagementButton *>(context);
    ManagementButton detector;
    auto wake = xTaskGetTickCount();
    for (;;) {
        const auto now_ms = static_cast<std::uint64_t>(esp_timer_get_time()) / 1000;
        if (detector.update(gpio_get_level(GPIO_NUM_0) == 0, now_ms)) {
            const bool toggle = true;
            xQueueSend(button.toggles_, &toggle, 0);
        }
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(20));
    }
}

} // namespace attendance
