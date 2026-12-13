#pragma once

#include "device_setup.hpp"

#include <atomic>

#include "esp_event.h"
#include "esp_netif.h"

namespace attendance {

inline constexpr auto trial_wifi_profile_namespace = "step8_demo";

// The application initializes NVS before creating the controller and owns the namespace.
class NvsWifiProfileStore final : public WifiProfileStore {
public:
    explicit NvsWifiProfileStore(const char *storage_namespace) : storage_namespace_(storage_namespace) {}
    WifiProfileLoad load(WifiProfile &profile) override;
    bool save(const WifiProfile &profile) override;

private:
    const char *storage_namespace_;
};

// One instance owns the station interface for the lifetime of the firmware.
class EspWifiStation final : public WifiStation {
public:
    bool connect(const WifiProfile &profile, std::uint64_t attempt) override;
    void stop() override;
    void poll(DeviceSetup &setup, std::uint64_t now_ms);
    bool open_setup_ap(const char *password);
    void close_setup_ap();

private:
    enum class Phase { idle, starting, connecting, online, stopping };

    bool initialize();
    bool start_station(const WifiProfile &profile);
    bool station_has_ip() const;
    void request_stop();
    static void on_event(void *context, esp_event_base_t base, std::int32_t id, void *event_data);

    esp_netif_t *netif_ = nullptr;
    esp_netif_t *setup_ap_ = nullptr;
    bool setup_ap_enabled_ = false;
    bool initialization_attempted_ = false;
    bool initialized_ = false;
    Phase phase_ = Phase::idle;
    bool stop_pending_ = false;
    std::uint64_t attempt_ = 0;
    std::optional<WifiProfile> pending_profile_;
    std::atomic_uint32_t events_{0};
};

} // namespace attendance
