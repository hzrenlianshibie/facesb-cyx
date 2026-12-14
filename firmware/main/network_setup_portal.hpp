#pragma once

#include <atomic>
#include <string>
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

namespace attendance {

struct SetupRequest {
    bool bind;
    char first[193];
    char second[129];
    char third[129];
};

class NetworkSetupPortal {
public:
    bool start();
    void stop();
    bool take(SetupRequest &request);
    void report(const char *status) { status_.store(status); }
private:
    static esp_err_t serve(httpd_req_t *request);
    httpd_handle_t server_ = nullptr;
    QueueHandle_t queue_ = nullptr;
    std::string nonce_;
    std::atomic<const char *> status_{"ready"};
};

} // namespace attendance
