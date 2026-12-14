#pragma once

#include "attendance_upload.hpp"

#include <atomic>

#include "esp_event.h"

namespace step9 {

class TestStation {
public:
    bool set_online(bool enabled);
    void poll(std::uint64_t uptime_ms);
    bool online() const;

private:
    bool initialize();
    static void on_event(void *context, esp_event_base_t base, std::int32_t id, void *data);

    bool initialization_attempted_ = false;
    bool initialized_ = false;
    bool enabled_ = false;
    std::uint64_t next_connect_ms_ = 0;
    std::atomic_bool should_connect_{false};
    std::atomic_bool has_ip_{false};
};

bool demo_endpoint_configured();
bool set_server_url_override(std::string_view url);
std::string canonical_server_url(std::string_view url);
attendance::UploadResponse activate_at(std::string_view server, std::string_view path, std::string_view body);
std::string active_server_url();
attendance::UploadResponse http_get(std::string_view path, std::string_view bearer_token);
attendance::UploadResponse http_get_binary(std::string_view path, std::string_view bearer_token,
                                         std::size_t max_bytes = 131072);
attendance::UploadResponse http_post(std::string_view path, std::string_view body, std::string_view bearer_token);
attendance::UploadResponse post_demo_events(std::string_view path, std::string_view body);

} // namespace step9
