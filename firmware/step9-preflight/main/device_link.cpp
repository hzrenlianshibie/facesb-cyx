#include "device_link.hpp"

#include <cstring>
#include <limits>
#include <mutex>
#include <utility>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "sdkconfig.h"

namespace step9 {
namespace {

constexpr auto tag = "offline-link";
constexpr auto demo_bearer_token = "demo-terminal-key";
constexpr std::uint64_t reconnect_ms = 5000;
constexpr std::size_t max_response_bytes = 8192;
constexpr std::size_t max_server_url_bytes = 192;

std::mutex &server_url_mutex()
{
    static std::mutex mutex;
    return mutex;
}

std::string &server_url_storage()
{
    static std::string value;
    return value;
}

std::string normalize_server_url(std::string_view base)
{
    constexpr std::string_view http = "http://";
    constexpr std::string_view https = "https://";
    std::string_view rest;
    if (base.substr(0, http.size()) == http) {
        rest = base.substr(http.size());
    } else if (base.substr(0, https.size()) == https) {
        rest = base.substr(https.size());
    } else {
        return {};
    }
    while (!base.empty() && base.back() == '/') {
        base.remove_suffix(1);
        rest.remove_suffix(1);
    }
    if (base.size() > max_server_url_bytes || rest.empty() || rest.front() == '/'
        || rest.find_first_of("?#@\\ \r\n\t") != std::string_view::npos
        || rest.find("//") != std::string_view::npos) {
        return {};
    }
    return std::string(base);
}

bool checked(esp_err_t error, const char *operation)
{
    if (error != ESP_OK) {
        ESP_LOGW(tag, "STEP9 %s %s", operation, esp_err_to_name(error));
        return false;
    }
    return true;
}

struct ResponseBuffer {
    std::string body;
    std::size_t limit = max_response_bytes;
    bool overflow = false;
};

esp_err_t collect_response(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len != 0) {
        auto &response = *static_cast<ResponseBuffer *>(event->user_data);
        if (event->data_len < 0 || !event->data
            || static_cast<std::size_t>(event->data_len) > response.limit - response.body.size()) {
            response.overflow = true;
            return ESP_FAIL;
        }
        response.body.append(static_cast<const char *>(event->data), event->data_len);
    }
    return ESP_OK;
}

} // namespace

bool demo_endpoint_configured()
{
    return !active_server_url().empty();
}

bool set_server_url_override(std::string_view url)
{
    const auto normalized = normalize_server_url(url);
    if (normalized.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(server_url_mutex());
    server_url_storage() = normalized;
    return true;
}

std::string canonical_server_url(std::string_view url)
{
    return normalize_server_url(url);
}

std::string active_server_url()
{
    std::lock_guard<std::mutex> lock(server_url_mutex());
    if (!server_url_storage().empty()) {
        return server_url_storage();
    }
    return normalize_server_url(CONFIG_ATTENDANCE_STEP9_SERVER_URL);
}

bool TestStation::initialize()
{
    if (initialization_attempted_) {
        return initialized_;
    }
    constexpr std::string_view ssid = CONFIG_ATTENDANCE_STEP9_WIFI_SSID;
    constexpr std::string_view password = CONFIG_ATTENDANCE_STEP9_WIFI_PASSWORD;
    wifi_config_t config{};
    if (!demo_endpoint_configured() || ssid.empty() || ssid.size() > sizeof(config.sta.ssid)
        || password.size() > sizeof(config.sta.password)) {
        ESP_LOGW(tag, "STEP9 SETTINGS_REQUIRED configure test SSID and LAN HTTP endpoint");
        return false;
    }
    initialization_attempted_ = true;
    if (!checked(esp_netif_init(), "NETIF_INIT") || !checked(esp_event_loop_create_default(), "EVENT_INIT")
        || !esp_netif_create_default_wifi_sta()) {
        return false;
    }

    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    std::memcpy(config.sta.ssid, ssid.data(), ssid.size());
    std::memcpy(config.sta.password, password.data(), password.size());
    initialized_ = checked(esp_wifi_init(&init), "WIFI_INIT")
        && checked(esp_wifi_set_storage(WIFI_STORAGE_RAM), "WIFI_STORAGE")
        && checked(esp_wifi_set_mode(WIFI_MODE_STA), "WIFI_MODE")
        && checked(esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW20), "WIFI_BW20")
        && checked(esp_wifi_set_ps(WIFI_PS_NONE), "WIFI_PS_NONE")
        && checked(esp_wifi_set_config(WIFI_IF_STA, &config), "WIFI_CONFIG")
        && checked(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, this), "WIFI_EVENTS")
        && checked(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_event, this), "IP_EVENTS");
    return initialized_;
}

bool TestStation::set_online(bool enabled)
{
    if (enabled_ == enabled) {
        return true;
    }
    if (enabled) {
        if (!initialize() || !checked(esp_wifi_start(), "WIFI_START")) {
            return false;
        }
        next_connect_ms_ = 0;
    } else {
        if (!checked(esp_wifi_stop(), "WIFI_STOP")) {
            return false;
        }
        has_ip_ = false;
    }
    enabled_ = enabled;
    return true;
}

void TestStation::poll(std::uint64_t uptime_ms)
{
    if (enabled_ && uptime_ms >= next_connect_ms_ && should_connect_.exchange(false)) {
        next_connect_ms_ = uptime_ms + reconnect_ms;
        if (!checked(esp_wifi_connect(), "WIFI_CONNECT")) {
            should_connect_ = true;
        }
    }
}

bool TestStation::online() const
{
    return enabled_ && has_ip_;
}

void TestStation::on_event(void *context, esp_event_base_t base, std::int32_t id, void *)
{
    auto &station = *static_cast<TestStation *>(context);
    if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED)) {
        station.has_ip_ = false;
        station.should_connect_ = true;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_STOP) {
        station.has_ip_ = false;
        station.should_connect_ = false;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        station.has_ip_ = true;
        station.should_connect_ = false;
        ESP_LOGI(tag, "STEP9 WIFI_READY");
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        station.has_ip_ = false;
    }
}

attendance::UploadResponse http_request(esp_http_client_method_t method, std::string_view path,
                                        std::string_view body, std::string_view bearer_token,
                                        std::size_t max_bytes = max_response_bytes, std::string_view server = {})
{
    auto url = server.empty() ? active_server_url() : normalize_server_url(server);
    if (url.empty() || body.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return {};
    }
    url += path;

    ResponseBuffer response{{}, max_bytes, false};
    esp_http_client_config_t config{};
    config.url = url.c_str();
    config.method = method;
    config.timeout_ms = 4000;
    config.disable_auto_redirect = true;
    config.event_handler = collect_response;
    config.user_data = &response;
    if (url.rfind("https://", 0) == 0) {
        config.crt_bundle_attach = esp_crt_bundle_attach;
    }
    const auto client = esp_http_client_init(&config);
    if (!client) {
        return {};
    }

    bool ok = true;
    if (!bearer_token.empty()) {
        std::string auth = "Bearer ";
        auth.append(bearer_token.begin(), bearer_token.end());
        ok = checked(esp_http_client_set_header(client, "Authorization", auth.c_str()), "HTTP_AUTH");
    }
    if (ok && method == HTTP_METHOD_POST) {
        ok = checked(esp_http_client_set_header(client, "Content-Type", "application/json"), "HTTP_CONTENT_TYPE")
            && checked(esp_http_client_set_post_field(client, body.data(), static_cast<int>(body.size())), "HTTP_BODY");
    }
    const bool complete = ok && checked(esp_http_client_perform(client), method == HTTP_METHOD_GET ? "HTTP_GET" : "HTTP_POST")
        && !response.overflow && esp_http_client_is_complete_data_received(client);
    const auto status = complete ? esp_http_client_get_status_code(client) : 0;
    esp_http_client_cleanup(client);
    return {status, std::move(response.body)};
}

attendance::UploadResponse http_get(std::string_view path, std::string_view bearer_token)
{
    return http_request(HTTP_METHOD_GET, path, {}, bearer_token, max_response_bytes);
}

attendance::UploadResponse http_get_binary(std::string_view path, std::string_view bearer_token, std::size_t max_bytes)
{
    return http_request(HTTP_METHOD_GET, path, {}, bearer_token, max_bytes);
}

attendance::UploadResponse http_post(std::string_view path, std::string_view body, std::string_view bearer_token)
{
    return http_request(HTTP_METHOD_POST, path, body, bearer_token);
}

attendance::UploadResponse activate_at(std::string_view server, std::string_view path, std::string_view body)
{
    if (server.empty()) return {};
    return http_request(HTTP_METHOD_POST, path, body, {}, max_response_bytes, server);
}

attendance::UploadResponse post_demo_events(std::string_view path, std::string_view body)
{
    return http_post(path, body, demo_bearer_token);
}

} // namespace step9
