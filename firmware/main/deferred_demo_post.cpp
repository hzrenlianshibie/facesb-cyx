#include "deferred_demo_post.hpp"

#include "device_link.hpp"

#include <atomic>
#include <string>
#include <utility>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

namespace attendance {
namespace {

constexpr auto tag = "attendance-upload";
constexpr std::uint32_t idle = 0;
constexpr std::uint32_t queued = 1;
constexpr std::uint32_t finished = 2;

struct Core {
    std::string path;
    std::string body;
    std::string bearer_token;
    UploadResponse response;
    std::atomic<std::uint32_t> stage{idle};
    TaskHandle_t task = nullptr;
};

Core &core()
{
    static Core instance;
    return instance;
}

std::uint64_t uptime_ms()
{
    return static_cast<std::uint64_t>(esp_timer_get_time()) / 1000;
}

void post_task(void *)
{
    auto &slot = core();
    for (;;) {
        if (slot.stage.load(std::memory_order_acquire) != queued) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        const auto started_ms = uptime_ms();
        auto response = step9::http_post(slot.path, slot.body, slot.bearer_token);
        response.started_uptime_ms = started_ms;
        response.finished_uptime_ms = uptime_ms();
        slot.response = std::move(response);
        slot.path.clear();
        slot.body.clear();
        slot.bearer_token.clear();
        slot.stage.store(finished, std::memory_order_release);
    }
}

} // namespace

bool DeferredDemoPost::begin(std::string_view path, std::string_view body, std::string_view bearer_token)
{
    auto &slot = core();
    if (slot.stage.load(std::memory_order_acquire) != idle) {
        return false;
    }
    slot.path.assign(path.begin(), path.end());
    slot.body.assign(body.begin(), body.end());
    slot.bearer_token.assign(bearer_token.begin(), bearer_token.end());
    slot.response = {};
    slot.stage.store(queued, std::memory_order_release);
    if (slot.task) {
        xTaskNotifyGive(slot.task);
        return true;
    }
    if (xTaskCreatePinnedToCore(post_task, "attendance_http", 8 * 1024, nullptr, 1, &slot.task, 0) == pdPASS
        || xTaskCreatePinnedToCoreWithCaps(post_task, "attendance_http", 8 * 1024, nullptr, 1, &slot.task, 0,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        return true;
    }
    slot.task = nullptr;
    slot.path.clear();
    slot.body.clear();
    slot.bearer_token.clear();
    slot.stage.store(idle, std::memory_order_release);
    ESP_LOGW(tag, "HTTP_TASK_FAILED");
    return false;
}

std::optional<UploadResponse> DeferredDemoPost::poll()
{
    auto &slot = core();
    if (slot.stage.load(std::memory_order_acquire) != finished) {
        return std::nullopt;
    }
    auto response = std::move(slot.response);
    slot.response = {};
    slot.stage.store(idle, std::memory_order_release);
    return response;
}

} // namespace attendance
