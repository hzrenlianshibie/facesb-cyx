#include "device_setup.hpp"

#include <algorithm>
#include <utility>

namespace attendance {

const char *wifi_state_name(WifiState state)
{
    switch (state) {
    case WifiState::unconfigured: return "unconfigured";
    case WifiState::connecting: return "connecting";
    case WifiState::online: return "online";
    case WifiState::waiting_retry: return "waiting_retry";
    case WifiState::storage_error: return "storage_error";
    case WifiState::paused: return "paused";
    }
    return "unknown";
}

const char *wifi_change_name(WifiChange change)
{
    switch (change) {
    case WifiChange::none: return "none";
    case WifiChange::testing: return "testing";
    case WifiChange::saved: return "saved";
    case WifiChange::connection_failed: return "connection_failed";
    case WifiChange::storage_error: return "storage_error";
    case WifiChange::cancelled: return "cancelled";
    }
    return "unknown";
}

const char *wifi_request_name(WifiRequest request)
{
    switch (request) {
    case WifiRequest::accepted: return "accepted";
    case WifiRequest::management_closed: return "management_closed";
    case WifiRequest::invalid_profile: return "invalid_profile";
    case WifiRequest::busy: return "busy";
    case WifiRequest::storage_error: return "storage_error";
    case WifiRequest::paused: return "paused";
    }
    return "unknown";
}

bool WifiProfile::valid() const
{
    if (ssid.empty() || ssid.size() > max_ssid_bytes || ssid.find('\0') != std::string::npos) {
        return false;
    }
    if (password.empty()) {
        return true;
    }
    if (password.size() == max_password_bytes) {
        return std::all_of(password.begin(), password.end(), [](char character) {
            return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f')
                || (character >= 'A' && character <= 'F');
        });
    }
    return password.size() >= 8 && password.size() < max_password_bytes
        && std::all_of(password.begin(), password.end(), [](char character) {
            return character >= ' ' && character <= '~';
        });
}

DeviceSetup::DeviceSetup(WifiProfileStore &store, WifiStation &station, LocalMemberActions &members)
    : store_(store), station_(station), members_(members)
{
}

void DeviceSetup::start(std::uint64_t now_ms)
{
    if (started_) {
        return;
    }
    started_ = true;
    WifiProfile profile;
    switch (store_.load(profile)) {
    case WifiProfileLoad::missing:
        break;
    case WifiProfileLoad::found:
        if (profile.valid()) {
            saved_profile_ = std::move(profile);
            connect(*saved_profile_, now_ms);
            break;
        }
        [[fallthrough]];
    case WifiProfileLoad::error:
        wifi_state_ = WifiState::storage_error;
        break;
    }
}

void DeviceSetup::open_management(std::uint64_t now_ms)
{
    if (started_) {
        poll(now_ms);
        management_started_ms_ = now_ms;
    }
}

void DeviceSetup::set_wifi_enabled(bool enabled, std::uint64_t now_ms)
{
    if (!started_ || wifi_state_ == WifiState::storage_error || enabled == (wifi_state_ != WifiState::paused)) {
        return;
    }
    if (!enabled) {
        connection_failed(WifiChange::cancelled, now_ms);
        wifi_state_ = WifiState::paused;
    } else if (saved_profile_) {
        connect(*saved_profile_, now_ms);
    } else {
        wifi_state_ = WifiState::unconfigured;
    }
}

void DeviceSetup::close_management(std::uint64_t now_ms)
{
    management_started_ms_.reset();
    if (trial_profile_) {
        connection_failed(WifiChange::cancelled, now_ms);
    }
}

bool DeviceSetup::management_open(std::uint64_t now_ms) const
{
    return management_started_ms_ && now_ms - *management_started_ms_ < management_window_ms;
}

std::uint64_t DeviceSetup::management_remaining_ms(std::uint64_t now_ms) const
{
    return management_open(now_ms) ? management_window_ms - (now_ms - *management_started_ms_) : 0;
}

WifiRequest DeviceSetup::configure_wifi(const WifiProfile &profile, std::uint64_t now_ms)
{
    poll(now_ms);
    if (!management_open(now_ms)) {
        return WifiRequest::management_closed;
    }
    if (wifi_state_ == WifiState::paused) {
        return WifiRequest::paused;
    }
    if (!profile.valid()) {
        return WifiRequest::invalid_profile;
    }
    if (trial_profile_) {
        return WifiRequest::busy;
    }
    if (wifi_state_ == WifiState::storage_error) {
        return WifiRequest::storage_error;
    }
    if (active_attempt_) {
        active_attempt_ = 0;
        station_.stop();
    }
    trial_profile_ = profile;
    wifi_change_ = WifiChange::testing;
    connect(*trial_profile_, now_ms);
    return WifiRequest::accepted;
}

MemberActionResult DeviceSetup::manage_member(MemberAction action, std::uint32_t member_key,
                                               std::uint64_t now_ms)
{
    poll(now_ms);
    if (!management_open(now_ms)) {
        return MemberActionResult::management_closed;
    }
    if (member_key == 0) {
        return MemberActionResult::invalid_member;
    }
    return members_.perform(action, member_key);
}

void DeviceSetup::connect(const WifiProfile &profile, std::uint64_t now_ms)
{
    active_attempt_ = ++attempt_counter_;
    wifi_state_ = WifiState::connecting;
    wifi_state_since_ms_ = now_ms;
    if (!station_.connect(profile, active_attempt_)) {
        connection_failed(WifiChange::connection_failed, now_ms);
    }
}

void DeviceSetup::connection_failed(WifiChange trial_result, std::uint64_t now_ms)
{
    active_attempt_ = 0;
    station_.stop();
    if (trial_profile_) {
        trial_profile_.reset();
        wifi_change_ = trial_result;
    }
    wifi_state_ = saved_profile_ ? WifiState::waiting_retry : WifiState::unconfigured;
    wifi_state_since_ms_ = now_ms;
}

void DeviceSetup::poll(std::uint64_t now_ms)
{
    if (management_started_ms_ && !management_open(now_ms)) {
        close_management(now_ms);
    }
    const auto elapsed_ms = now_ms - wifi_state_since_ms_;
    if (wifi_state_ == WifiState::connecting && elapsed_ms >= connect_timeout_ms) {
        connection_failed(WifiChange::connection_failed, now_ms);
    } else if (wifi_state_ == WifiState::waiting_retry && elapsed_ms >= retry_delay_ms) {
        connect(*saved_profile_, now_ms);
    }
}

void DeviceSetup::on_wifi_event(std::uint64_t attempt, WifiEvent event, std::uint64_t now_ms)
{
    poll(now_ms);
    if (attempt == 0 || attempt != active_attempt_) {
        return;
    }
    if (event == WifiEvent::disconnected) {
        connection_failed(WifiChange::connection_failed, now_ms);
        return;
    }
    if (event != WifiEvent::got_ip || wifi_state_ != WifiState::connecting) {
        return;
    }
    if (trial_profile_) {
        if (!store_.save(*trial_profile_)) {
            connection_failed(WifiChange::storage_error, now_ms);
            return;
        }
        saved_profile_ = std::move(trial_profile_);
        trial_profile_.reset();
        wifi_change_ = WifiChange::saved;
    }
    wifi_state_ = WifiState::online;
}

} // namespace attendance
