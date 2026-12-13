#include "device_setup.hpp"
#include "file_flash.hpp"
#include "wifi_profile_record.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <utility>
#include <vector>

namespace {

using namespace attendance;
using attendance_test::require;

const WifiProfile first_network{"Test-Net-1", "test-only-01"};
const WifiProfile second_network{"Test-Net-2", "test-only-02"};

class FileProfiles final : public WifiProfileStore {
public:
    explicit FileProfiles(std::filesystem::path path) : path_(std::move(path)) {}

    WifiProfileLoad load(WifiProfile &profile) override
    {
        std::error_code error;
        const bool exists = std::filesystem::exists(path_, error);
        if (!exists) {
            return error ? WifiProfileLoad::error : WifiProfileLoad::missing;
        }
        WifiProfileRecord record;
        const auto size = std::filesystem::file_size(path_, error);
        if (error || size > record.bytes.size()) {
            return WifiProfileLoad::error;
        }
        record.size = static_cast<std::size_t>(size);
        std::ifstream file(path_, std::ios::binary);
        if (!file.read(reinterpret_cast<char *>(record.bytes.data()), static_cast<std::streamsize>(record.size))) {
            return WifiProfileLoad::error;
        }
        auto decoded = record.decode();
        if (!decoded) {
            return WifiProfileLoad::error;
        }
        profile = std::move(*decoded);
        return WifiProfileLoad::found;
    }

    bool save(const WifiProfile &profile) override
    {
        if (fail_write) {
            return false;
        }
        const auto record = WifiProfileRecord::encode(profile);
        if (!record) {
            return false;
        }
        std::ofstream file(path_, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char *>(record->bytes.data()), static_cast<std::streamsize>(record->size));
        file.close();
        ++writes;
        return file.good();
    }

    bool fail_write = false;
    int writes = 0;

private:
    std::filesystem::path path_;
};

struct Connection {
    WifiProfile profile;
    std::uint64_t attempt;
};

class SimulatedStation final : public WifiStation {
public:
    bool connect(const WifiProfile &profile, std::uint64_t attempt) override
    {
        connections.push_back({profile, attempt});
        return can_start;
    }

    void stop() override { ++stops; }

    std::uint64_t latest_attempt_for(const WifiProfile &expected) const
    {
        require(!connections.empty() && connections.back().profile.ssid == expected.ssid
                    && connections.back().profile.password == expected.password,
                "station tried the expected complete profile");
        return connections.back().attempt;
    }

    std::vector<Connection> connections;
    int stops = 0;
    bool can_start = true;
};

class SimulatedMembers final : public LocalMemberActions {
public:
    MemberActionResult perform(MemberAction action, std::uint32_t key) override
    {
        ++calls;
        if (next_result != MemberActionResult::ok) {
            return std::exchange(next_result, MemberActionResult::ok);
        }
        switch (action) {
        case MemberAction::enroll:
            return enrolled.insert(key).second ? MemberActionResult::ok : MemberActionResult::already_enrolled;
        case MemberAction::preview_voice:
            if (enrolled.count(key) == 0) {
                return MemberActionResult::not_found;
            }
            last_preview = key;
            return MemberActionResult::ok;
        case MemberAction::remove:
            return enrolled.erase(key) ? MemberActionResult::ok : MemberActionResult::not_found;
        }
        return MemberActionResult::invalid_member;
    }

    int calls = 0;
    std::uint32_t last_preview = 0;
    MemberActionResult next_result = MemberActionResult::ok;
    std::set<std::uint32_t> enrolled;
};

void test_first_setup_and_reconnect(const std::filesystem::path &root)
{
    const auto file = root / "first-setup";
    std::filesystem::remove(file);
    FileProfiles store(file);
    SimulatedStation station;
    SimulatedMembers members;
    DeviceSetup setup(store, station, members);
    setup.start(0);
    require(setup.wifi_state() == WifiState::unconfigured && station.connections.empty(), "fresh boot stays offline");
    require(setup.configure_wifi(first_network, 1) == WifiRequest::management_closed, "reject unapproved setup");
    setup.open_management(2);
    require(setup.configure_wifi({"", ""}, 3) == WifiRequest::invalid_profile, "reject empty SSID");
    require(!WifiProfile{std::string(33, 'x'), ""}.valid() && !WifiProfile{"test", "short"}.valid()
                && !WifiProfile{std::string("a\0b", 3), ""}.valid()
                && !WifiProfile{"test", "invalid\npassword"}.valid()
                && !WifiProfile{"test", std::string(64, 'g')}.valid(), "reject invalid station profile bytes");
    require(WifiProfile{std::string(32, 'x'), ""}.valid() && WifiProfile{"test", std::string(64, 'a')}.valid(),
            "accept an open network or a 64-hex key at supported limits");

    require(setup.configure_wifi(first_network, 4) == WifiRequest::accepted, "try first configuration");
    const auto failed_trial = station.latest_attempt_for(first_network);
    setup.on_wifi_event(failed_trial, WifiEvent::disconnected, 5);
    require(setup.wifi_change() == WifiChange::connection_failed && setup.wifi_state() == WifiState::unconfigured,
            "failed first try leaves device available for setup");
    require(setup.configure_wifi(first_network, 6) == WifiRequest::accepted, "correct and retry configuration");
    const auto first_trial = station.latest_attempt_for(first_network);
    require(setup.configure_wifi(second_network, 7) == WifiRequest::busy, "serialize trials");
    setup.on_wifi_event(failed_trial, WifiEvent::got_ip, 8);
    require(setup.wifi_change() == WifiChange::testing && !std::filesystem::exists(file),
            "only the current trial can establish an IP and save");
    setup.on_wifi_event(first_trial, WifiEvent::got_ip, 9);
    setup.on_wifi_event(first_trial, WifiEvent::got_ip, 10);
    require(setup.wifi_change() == WifiChange::saved && setup.wifi_state() == WifiState::online && store.writes == 1,
            "IP acquired and profile saved exactly once");

    FileProfiles reopened(file);
    SimulatedStation restarted_station;
    DeviceSetup restarted(reopened, restarted_station, members);
    restarted.start(0);
    const auto boot_attempt = restarted_station.latest_attempt_for(first_network);
    require(!restarted.management_open(0), "management state closes on reboot");
    restarted.on_wifi_event(boot_attempt, WifiEvent::got_ip, 100);
    restarted.on_wifi_event(boot_attempt, WifiEvent::disconnected, 200);
    restarted.poll(200 + DeviceSetup::retry_delay_ms - 1);
    require(restarted.wifi_state() == WifiState::waiting_retry && restarted_station.connections.size() == 1,
            "drop waits without starting repeated connections");
    restarted.poll(200 + DeviceSetup::retry_delay_ms);
    const auto retry = restarted_station.latest_attempt_for(first_network);
    require(retry != boot_attempt, "retry uses a new attempt ID");
    restarted.on_wifi_event(boot_attempt, WifiEvent::disconnected, 5201);
    restarted.on_wifi_event(retry, WifiEvent::got_ip, 5202);
    require(restarted.wifi_state() == WifiState::online && reopened.writes == 0,
            "reconnect ignores stale disconnect and preserves the saved profile");
    std::cout << "PASS first setup, failed network and correction, save before reporting, reboot and reconnect\n";
}

void test_reconfigure(const std::filesystem::path &root)
{
    FileProfiles store(root / "switch-network");
    require(store.save(first_network), "seed saved network");
    SimulatedStation station;
    SimulatedMembers members;
    DeviceSetup setup(store, station, members);
    setup.start(0);
    setup.on_wifi_event(station.latest_attempt_for(first_network), WifiEvent::got_ip, 1);
    setup.open_management(2);

    station.can_start = false;
    require(setup.configure_wifi(second_network, 3) == WifiRequest::accepted
                && setup.wifi_change() == WifiChange::connection_failed && station.stops == 2,
            "handle immediate station failure and stop former trial");
    station.can_start = true;
    require(setup.configure_wifi(second_network, 4) == WifiRequest::accepted, "try replacement again");
    const auto expired = station.latest_attempt_for(second_network);
    setup.poll(4 + DeviceSetup::connect_timeout_ms);
    setup.on_wifi_event(expired, WifiEvent::got_ip, 5 + DeviceSetup::connect_timeout_ms);
    require(setup.wifi_change() == WifiChange::connection_failed && setup.wifi_state() == WifiState::waiting_retry,
            "timeout invalidates trial and late IP event");
    const auto resumed_at = 4 + DeviceSetup::connect_timeout_ms + DeviceSetup::retry_delay_ms;
    setup.poll(resumed_at);
    setup.on_wifi_event(station.latest_attempt_for(first_network), WifiEvent::got_ip, resumed_at + 1);

    store.fail_write = true;
    require(setup.configure_wifi(second_network, resumed_at + 2) == WifiRequest::accepted, "try network before store error");
    setup.on_wifi_event(station.latest_attempt_for(second_network), WifiEvent::got_ip, resumed_at + 3);
    FileProfiles reopened(root / "switch-network");
    WifiProfile disk;
    require(setup.wifi_change() == WifiChange::storage_error && setup.wifi_state() == WifiState::waiting_retry
                && reopened.load(disk) == WifiProfileLoad::found && disk.ssid == first_network.ssid,
            "failed storage never reports saved or leaves replacement online");

    store.fail_write = false;
    require(setup.configure_wifi(second_network, resumed_at + 4) == WifiRequest::accepted, "start cancellable trial");
    const auto cancelled = station.latest_attempt_for(second_network);
    setup.close_management(resumed_at + 5);
    setup.on_wifi_event(cancelled, WifiEvent::got_ip, resumed_at + 6);
    require(setup.wifi_change() == WifiChange::cancelled && store.writes == 1, "closing mode cancels pending change");

    const auto opened_at = resumed_at + 7;
    setup.open_management(opened_at);
    const auto expires_at = opened_at + DeviceSetup::management_window_ms;
    require(setup.configure_wifi(second_network, expires_at - 1) == WifiRequest::accepted, "try before mode expires");
    setup.on_wifi_event(station.latest_attempt_for(second_network), WifiEvent::got_ip, expires_at);
    require(setup.wifi_change() == WifiChange::cancelled && !setup.management_open(expires_at),
            "expiration cancels late IP and leaves the existing profile");
    setup.open_management(expires_at + 1);
    require(setup.configure_wifi(second_network, expires_at + 2) == WifiRequest::accepted, "start final replacement");
    setup.on_wifi_event(station.latest_attempt_for(second_network), WifiEvent::got_ip, expires_at + 3);
    require(setup.wifi_change() == WifiChange::saved && reopened.load(disk) == WifiProfileLoad::found
                && disk.ssid == second_network.ssid && disk.password == second_network.password,
            "successful replacement persists both fields");

    std::ofstream damaged(root / "switch-network", std::ios::binary | std::ios::trunc);
    damaged.put(static_cast<char>(WifiProfileRecord::version));
    damaged.close();
    require(damaged.good(), "seed invalid saved profile for recovery guard");
    SimulatedStation restarted_station;
    DeviceSetup restarted(reopened, restarted_station, members);
    restarted.start(0);
    restarted.open_management(1);
    require(restarted.wifi_state() == WifiState::storage_error && restarted_station.connections.empty()
                && restarted.configure_wifi(first_network, 2) == WifiRequest::storage_error,
            "reject corrupt persisted profile and avoid overwriting it implicitly");
    std::cout << "PASS replacement timeout, stale events, save failure, cancellation, and persisted correction\n";
}

void test_local_management(const std::filesystem::path &root)
{
    FileProfiles store(root / "offline-admin");
    SimulatedStation station;
    SimulatedMembers members;
    DeviceSetup setup(store, station, members);
    setup.start(0);
    constexpr std::uint32_t alice = 1;
    require(setup.manage_member(MemberAction::enroll, alice, 1) == MemberActionResult::management_closed,
            "lock member changes outside management");
    setup.open_management(2);
    require(setup.manage_member(MemberAction::enroll, 0, 3) == MemberActionResult::invalid_member && members.calls == 0,
            "reject invalid member before attempting hardware actions");
    members.next_result = MemberActionResult::no_face;
    require(setup.manage_member(MemberAction::enroll, alice, 4) == MemberActionResult::no_face && members.enrolled.empty(),
            "failed capture does not enroll a member");
    require(setup.manage_member(MemberAction::enroll, alice, 5) == MemberActionResult::ok
                && setup.manage_member(MemberAction::enroll, alice, 6) == MemberActionResult::already_enrolled,
            "enroll valid member offline and reject duplicate enrollment");
    members.next_result = MemberActionResult::playback_error;
    require(setup.manage_member(MemberAction::preview_voice, alice, 7) == MemberActionResult::playback_error,
            "propagate failed voice preview");
    require(setup.manage_member(MemberAction::preview_voice, alice, 8) == MemberActionResult::ok
                && members.last_preview == alice, "preview the selected member");
    members.next_result = MemberActionResult::storage_error;
    require(setup.manage_member(MemberAction::remove, alice, 9) == MemberActionResult::storage_error
                && members.enrolled.count(alice) == 1, "failed deletion does not report success");
    require(setup.manage_member(MemberAction::remove, alice, 10) == MemberActionResult::ok
                && setup.manage_member(MemberAction::remove, alice, 11) == MemberActionResult::not_found
                && setup.manage_member(MemberAction::preview_voice, alice, 12) == MemberActionResult::not_found,
            "deleted member cannot be previewed or deleted a second time");
    const int final_calls = members.calls;
    require(setup.manage_member(MemberAction::enroll, alice, 2 + DeviceSetup::management_window_ms)
                == MemberActionResult::management_closed && members.calls == final_calls && station.connections.empty(),
            "expired offline management rejects further operations before calling the member service");
    std::cout << "PASS offline management gate, enroll, preview, remove, action failures, and automatic lock\n";
}

void test_wifi_profile_record()
{
    const WifiProfile longest_profile{std::string(32, 'A'), std::string(64, 'f')};
    const auto encoded = WifiProfileRecord::encode(longest_profile);
    require(encoded && encoded->size == encoded->bytes.size(), "encode maximum-length profile");
    const auto decoded = encoded->decode();
    require(decoded && decoded->ssid == longest_profile.ssid && decoded->password == longest_profile.password,
            "round-trip exact SSID and password bytes");
    const auto open_profile = WifiProfileRecord::encode({"Guest Network", ""});
    require(open_profile && open_profile->decode() && open_profile->decode()->password.empty(),
            "round-trip open profile");
    require(!WifiProfileRecord::encode({"Network", "short"}), "invalid data never becomes a storage record");

    auto broken = *encoded;
    broken.bytes[0]++;
    require(!broken.decode(), "reject unknown profile version");
    broken = *encoded;
    broken.size--;
    require(!broken.decode(), "reject truncated record");
    broken = *encoded;
    broken.bytes[WifiProfileRecord::header_size] = 0;
    require(!broken.decode(), "reject embedded terminator in stored SSID");
    std::cout << "PASS Wi-Fi profile blob round-trip, format limits, and invalid records\n";
}

} // namespace

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "expected a simulation directory");
        const std::filesystem::path root(argv[1]);
        std::filesystem::create_directories(root);
        test_wifi_profile_record();
        test_first_setup_and_reconnect(root);
        test_reconfigure(root);
        test_local_management(root);
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
