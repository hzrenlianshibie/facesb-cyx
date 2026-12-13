#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

namespace attendance {

class BootManagementButton {
public:
    bool start();
    bool take_toggle();

private:
    static void sample(void *context);
    QueueHandle_t toggles_ = nullptr;
};

} // namespace attendance
