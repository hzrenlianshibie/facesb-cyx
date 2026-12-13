#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace attendance {

struct WifiProfile {
    static constexpr std::size_t max_ssid_bytes = 32;
    static constexpr std::size_t max_password_bytes = 64;

    std::string ssid;
    std::string password;

    bool valid() const;
};

enum class WifiProfileLoad { missing, found, error };

class WifiProfileStore {
public:
    virtual ~WifiProfileStore() = default;
    virtual WifiProfileLoad load(WifiProfile &profile) = 0;
    virtual bool save(const WifiProfile &profile) = 0;
};

enum class WifiEvent { got_ip, disconnected };

class WifiStation {
public:
    virtual ~WifiStation() = default;
    // Report events later, on the controller loop, with the ID of the connection that produced them.
    virtual bool connect(const WifiProfile &profile, std::uint64_t attempt) = 0;
    virtual void stop() = 0;
};

enum class WifiState { unconfigured, connecting, online, waiting_retry, storage_error, paused };
enum class WifiChange { none, testing, saved, connection_failed, storage_error, cancelled };
enum class WifiRequest { accepted, management_closed, invalid_profile, busy, storage_error, paused };

const char *wifi_state_name(WifiState state);
const char *wifi_change_name(WifiChange change);
const char *wifi_request_name(WifiRequest request);

enum class MemberAction { enroll, preview_voice, remove };
enum class MemberActionResult {
    ok, management_closed, invalid_member, already_enrolled, not_found, no_face, multiple_faces,
    storage_error, playback_error,
};

class LocalMemberActions {
public:
    virtual ~LocalMemberActions() = default;
    virtual MemberActionResult perform(MemberAction action, std::uint32_t member_key) = 0;
};

// Owned by the device loop. Wi-Fi events, button events and requests are dispatched on that loop.
class DeviceSetup {
public:
    static constexpr std::uint64_t management_window_ms = 5 * 60 * 1000;
    static constexpr std::uint64_t connect_timeout_ms = 20 * 1000;
    static constexpr std::uint64_t retry_delay_ms = 5 * 1000;

    DeviceSetup(WifiProfileStore &store, WifiStation &station, LocalMemberActions &members);

    void start(std::uint64_t now_ms);
    // Suspend the radio for this boot without changing the saved profile.
    void set_wifi_enabled(bool enabled, std::uint64_t now_ms);
    void poll(std::uint64_t now_ms);
    void on_wifi_event(std::uint64_t attempt, WifiEvent event, std::uint64_t now_ms);
    WifiState wifi_state() const { return wifi_state_; }
    WifiChange wifi_change() const { return wifi_change_; }

    // Only the device's local management control should call this entry point.
    void open_management(std::uint64_t now_ms);
    void close_management(std::uint64_t now_ms);
    bool management_open(std::uint64_t now_ms) const;
    std::uint64_t management_remaining_ms(std::uint64_t now_ms) const;
    WifiRequest configure_wifi(const WifiProfile &profile, std::uint64_t now_ms);
    MemberActionResult manage_member(MemberAction action, std::uint32_t member_key, std::uint64_t now_ms);

private:
    void connect(const WifiProfile &profile, std::uint64_t now_ms);
    void connection_failed(WifiChange trial_result, std::uint64_t now_ms);

    WifiProfileStore &store_;
    WifiStation &station_;
    LocalMemberActions &members_;
    std::optional<WifiProfile> saved_profile_;
    std::optional<WifiProfile> trial_profile_;
    std::optional<std::uint64_t> management_started_ms_;
    WifiState wifi_state_ = WifiState::unconfigured;
    WifiChange wifi_change_ = WifiChange::none;
    std::uint64_t attempt_counter_ = 0;
    std::uint64_t active_attempt_ = 0;
    std::uint64_t wifi_state_since_ms_ = 0;
    bool started_ = false;
};

} // namespace attendance
