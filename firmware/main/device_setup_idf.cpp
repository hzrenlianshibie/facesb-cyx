#include "device_setup_idf.hpp"
#include "wifi_profile_record.hpp"

#include <cstring>
#include <utility>

#include "esp_log.h"
#include "esp_wifi.h"
#include "nvs.h"

namespace attendance {
namespace {

constexpr auto tag = "device-setup";
constexpr auto profile_key = "wifi_profile";
constexpr std::uint32_t station_started = 1 << 0;
constexpr std::uint32_t station_stopped = 1 << 1;
constexpr std::uint32_t station_got_ip = 1 << 2;
constexpr std::uint32_t station_disconnected = 1 << 3;
constexpr std::uint32_t station_lost_ip = 1 << 4;

bool checked(esp_err_t error, const char *operation)
{
    if (error == ESP_OK) {
        return true;
    }
    ESP_LOGW(tag, "%s: %s", operation, esp_err_to_name(error));
    return false;
}

} // namespace

WifiProfileLoad NvsWifiProfileStore::load(WifiProfile &profile)
{
    nvs_handle_t handle;
    const auto opened = nvs_open(storage_namespace_, NVS_READONLY, &handle);
    if (opened == ESP_ERR_NVS_NOT_FOUND) {
        return WifiProfileLoad::missing;
    }
    if (!checked(opened, "NVS open profile")) {
        return WifiProfileLoad::error;
    }
    WifiProfileRecord record;
    record.size = record.bytes.size();
    const auto read = nvs_get_blob(handle, profile_key, record.bytes.data(), &record.size);
    nvs_close(handle);
    if (read == ESP_ERR_NVS_NOT_FOUND) {
        return WifiProfileLoad::missing;
    }
    if (!checked(read, "NVS read profile")) {
        return WifiProfileLoad::error;
    }
    auto decoded = record.decode();
    if (!decoded) {
        ESP_LOGW(tag, "Invalid stored Wi-Fi profile");
        return WifiProfileLoad::error;
    }
    profile = std::move(*decoded);
    return WifiProfileLoad::found;
}

bool NvsWifiProfileStore::save(const WifiProfile &profile)
{
    const auto record = WifiProfileRecord::encode(profile);
    if (!record) {
        return false;
    }
    nvs_handle_t handle;
    if (!checked(nvs_open(storage_namespace_, NVS_READWRITE, &handle), "NVS open profile")) {
        return false;
    }
    const bool saved = checked(nvs_set_blob(handle, profile_key, record->bytes.data(), record->size), "NVS write profile")
        && checked(nvs_commit(handle), "NVS commit profile");
    nvs_close(handle);
    return saved;
}

bool EspWifiStation::initialize()
{
    if (initialization_attempted_) {
        return initialized_;
    }
    initialization_attempted_ = true;
    if (!checked(esp_netif_init(), "Network stack init")) {
        return false;
    }
    const auto event_loop = esp_event_loop_create_default();
    if (event_loop != ESP_ERR_INVALID_STATE && !checked(event_loop, "Event loop init")) {
        return false;
    }
    netif_ = esp_netif_create_default_wifi_sta();
    if (!netif_) {
        ESP_LOGE(tag, "Could not create station interface");
        return false;
    }
    const wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    initialized_ = checked(esp_wifi_init(&config), "Wi-Fi init")
        && checked(esp_wifi_set_storage(WIFI_STORAGE_RAM), "Wi-Fi RAM storage")
        && checked(esp_wifi_set_mode(WIFI_MODE_STA), "Wi-Fi station mode")
        && checked(esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW20), "Wi-Fi bandwidth 20MHz")
        && checked(esp_wifi_set_ps(WIFI_PS_NONE), "Wi-Fi power save none")
        && checked(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, this), "Wi-Fi handlers")
        && checked(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_event, this), "IP handlers");
    return initialized_;
}

bool EspWifiStation::connect(const WifiProfile &profile, std::uint64_t attempt)
{
    if (!profile.valid() || attempt == 0 || attempt_ != 0 || !initialize()) {
        return false;
    }
    pending_profile_ = profile;
    attempt_ = attempt;
    return true;
}

bool EspWifiStation::start_station(const WifiProfile &profile)
{
    wifi_config_t config{};
    static_assert(sizeof(config.sta.ssid) == WifiProfile::max_ssid_bytes);
    static_assert(sizeof(config.sta.password) == WifiProfile::max_password_bytes);
    std::memcpy(config.sta.ssid, profile.ssid.data(), profile.ssid.size());
    std::memcpy(config.sta.password, profile.password.data(), profile.password.size());
    config.sta.threshold.authmode = profile.password.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    return checked(esp_wifi_set_config(WIFI_IF_STA, &config), "Wi-Fi configure station")
        && checked(esp_wifi_start(), "Wi-Fi start station");
}

void EspWifiStation::request_stop()
{
    const auto result = esp_wifi_stop();
    stop_pending_ = false;
    if (result == ESP_OK) {
        phase_ = Phase::stopping;
    } else if (result == ESP_ERR_WIFI_NOT_STARTED) {
        phase_ = Phase::idle;
    } else {
        checked(result, "Wi-Fi stop station");
        stop_pending_ = true;
    }
}

void EspWifiStation::stop()
{
    attempt_ = 0;
    pending_profile_.reset();
    if (phase_ != Phase::idle && phase_ != Phase::stopping) {
        request_stop();
    }
}

bool EspWifiStation::station_has_ip() const
{
    esp_netif_ip_info_t ip{};
    wifi_ap_record_t ap{};
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK && esp_netif_is_netif_up(netif_)
        && esp_netif_get_ip_info(netif_, &ip) == ESP_OK && ip.ip.addr != 0;
}

void EspWifiStation::poll(DeviceSetup &setup, std::uint64_t now_ms)
{
    const auto events = events_.exchange(0);
    // The old station's STOP event lets ESP-NETIF finish teardown before another profile starts.
    if ((events & station_stopped) != 0) {
        if (phase_ != Phase::stopping && phase_ != Phase::idle && attempt_ != 0) {
            phase_ = Phase::idle;
            setup.on_wifi_event(attempt_, WifiEvent::disconnected, now_ms);
            return;
        }
        phase_ = Phase::idle;
        stop_pending_ = false;
    }
    if (stop_pending_ && pending_profile_) {
        // A new attempt can retry a failed stop without poll flooding the driver.
        request_stop();
        if (stop_pending_) {
            setup.on_wifi_event(attempt_, WifiEvent::disconnected, now_ms);
            return;
        }
    }
    if (phase_ == Phase::idle && pending_profile_) {
        const auto profile = std::exchange(pending_profile_, std::nullopt);
        if (start_station(*profile)) {
            phase_ = Phase::starting;
        } else {
            setup.on_wifi_event(attempt_, WifiEvent::disconnected, now_ms);
        }
        return;
    }
    if (phase_ == Phase::starting && (events & station_started) != 0) {
        phase_ = Phase::connecting;
        if (!checked(esp_wifi_connect(), "Wi-Fi associate")) {
            setup.on_wifi_event(attempt_, WifiEvent::disconnected, now_ms);
        }
        return;
    }
    if ((phase_ == Phase::connecting || phase_ == Phase::online) && attempt_ != 0) {
        if ((events & station_disconnected) != 0
            || (phase_ == Phase::online && (events & station_lost_ip) != 0 && !station_has_ip())) {
            setup.on_wifi_event(attempt_, WifiEvent::disconnected, now_ms);
        } else if (phase_ == Phase::connecting && (events & station_got_ip) != 0 && station_has_ip()) {
            phase_ = Phase::online;
            setup.on_wifi_event(attempt_, WifiEvent::got_ip, now_ms);
        }
    }
}

void EspWifiStation::on_event(void *context, esp_event_base_t base, std::int32_t id, void *event_data)
{
    auto &station = *static_cast<EspWifiStation *>(context);
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        station.events_.fetch_or(station_started);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_STOP) {
        station.events_.fetch_or(station_stopped);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        station.events_.fetch_or(station_disconnected);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP && event_data) {
        const auto &event = *static_cast<const ip_event_got_ip_t *>(event_data);
        if (event.esp_netif == station.netif_ && event.ip_info.ip.addr != 0) {
            station.events_.fetch_or(station_got_ip);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        // The SDK can deliver this after a previous disconnect. Check the current link on poll.
        station.events_.fetch_or(station_lost_ip);
    }
}

} // namespace attendance
