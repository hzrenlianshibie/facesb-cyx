#include "attendance_queue.hpp"
#include "attendance_upload.hpp"
#include "device_commands.hpp"
#include "device_credentials.hpp"
#include "face_feature_files.hpp"
#include "member_roster.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace attendance;
namespace fs = std::filesystem;

void require(bool condition, const char *message)
{
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

class MemoryBlobStorage final : public CommandHistoryStorage, public MemberRosterStorage {
public:
    bool read(std::vector<std::uint8_t> &bytes) override
    {
        if (fail_read) {
            return false;
        }
        bytes = data;
        return true;
    }

    bool write(const std::vector<std::uint8_t> &bytes) override
    {
        if (fail_write) {
            return false;
        }
        data = bytes;
        return true;
    }

    std::vector<std::uint8_t> data;
    bool fail_read = false;
    bool fail_write = false;
};

class FileBlobStorage final : public CommandHistoryStorage, public MemberRosterStorage {
public:
    explicit FileBlobStorage(fs::path path) : path_(std::move(path)) {}

    bool read(std::vector<std::uint8_t> &bytes) override
    {
        bytes.clear();
        if (!fs::exists(path_)) {
            return true;
        }
        std::ifstream input(path_, std::ios::binary);
        if (!input) {
            return false;
        }
        bytes.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        return input.good() || input.eof();
    }

    bool write(const std::vector<std::uint8_t> &bytes) override
    {
        std::ofstream output(path_, std::ios::binary | std::ios::trunc);
        if (!output) {
            return false;
        }
        if (!bytes.empty()) {
            output.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        return output.good();
    }

private:
    fs::path path_;
};

class MemoryCredentialStore final : public DeviceCredentialStore {
public:
    CredentialLoad load(DeviceCredentials &credentials) override
    {
        if (fail_load) {
            return CredentialLoad::error;
        }
        if (!stored) {
            return CredentialLoad::missing;
        }
        credentials = *stored;
        return CredentialLoad::found;
    }

    bool save(const DeviceCredentials &credentials) override
    {
        if (fail_save) {
            return false;
        }
        stored = credentials;
        return true;
    }

    bool clear() override
    {
        stored.reset();
        return true;
    }

    std::optional<DeviceCredentials> stored;
    bool fail_load = false;
    bool fail_save = false;
};

class MemoryClockStore final : public ClockAnchorStore {
public:
    bool read(std::uint32_t boot_id, std::optional<ClockAnchor> &anchor) override
    {
        if (has_anchor && boot_id == anchor_boot_id) {
            anchor = stored;
        } else {
            anchor.reset();
        }
        return true;
    }

    bool save(std::uint32_t boot_id, const ClockAnchor &anchor) override
    {
        has_anchor = true;
        anchor_boot_id = boot_id;
        stored = anchor;
        return true;
    }

    bool has_anchor = false;
    std::uint32_t anchor_boot_id = 0;
    ClockAnchor stored{};
};

class FileCredentialStore final : public DeviceCredentialStore {
public:
    explicit FileCredentialStore(fs::path path) : path_(std::move(path)) {}

    CredentialLoad load(DeviceCredentials &credentials) override
    {
        if (!fs::exists(path_)) {
            return CredentialLoad::missing;
        }
        std::ifstream input(path_);
        if (!std::getline(input, credentials.device_id) || !std::getline(input, credentials.device_token)) {
            return CredentialLoad::error;
        }
        return credentials.valid() ? CredentialLoad::found : CredentialLoad::error;
    }

    bool save(const DeviceCredentials &credentials) override
    {
        if (!credentials.valid()) {
            return false;
        }
        std::ofstream output(path_, std::ios::trunc);
        output << credentials.device_id << '\n' << credentials.device_token << '\n';
        return output.good();
    }

    bool clear() override
    {
        std::error_code ec;
        fs::remove(path_, ec);
        return !ec;
    }

private:
    fs::path path_;
};

class MockFaceStore final : public MemberFaceStore {
public:
    bool erase_member_face(std::uint32_t member_key) override
    {
        ++erase_calls;
        last_erased = member_key;
        return !fail_erase;
    }

    bool fail_erase = false;
    int erase_calls = 0;
    std::uint32_t last_erased = 0;
};

class RosterCommandTarget final : public MemberCommandTarget {
public:
    RosterCommandTarget(MemberRoster &roster, MemberFaceStore &faces) : roster_(roster), faces_(faces) {}

    std::optional<std::uint32_t> find_member_key_by_user_id(std::string_view user_id) const override
    {
        const auto *entry = roster_.find_by_user_id(user_id);
        return entry ? std::optional<std::uint32_t>(entry->key) : std::nullopt;
    }

    MemberRemoval remove_member_by_key(std::uint32_t member_key) override
    {
        ++remove_calls;
        return remove_member(member_key, roster_, faces_);
    }

    bool queue_remote_photo_enroll(std::int64_t command_id, std::uint32_t member_key,
                                   bool append_angle = false) override
    {
        queued_enroll_command_id = command_id;
        queued_enroll_member_key = member_key;
        queued_enroll_append_angle = append_angle;
        ++enroll_queue_calls;
        return allow_enroll;
    }

    int remove_calls = 0;
    int enroll_queue_calls = 0;
    std::int64_t queued_enroll_command_id = 0;
    std::uint32_t queued_enroll_member_key = 0;
    bool queued_enroll_append_angle = false;
    bool allow_enroll = true;

private:
    MemberRoster &roster_;
    MemberFaceStore &faces_;
};

class MockCommandTransport final : public CommandTransport {
public:
    UploadResponse get_commands(std::string_view path) override
    {
        last_get_path = std::string(path);
        return next_get;
    }

    UploadResponse post_command_ack(std::string_view path, std::string_view body) override
    {
        last_ack_path = std::string(path);
        last_ack_body = std::string(body);
        ++ack_calls;
        return next_ack;
    }

    UploadResponse next_get{200, "{\"commands\":[]}"};
    UploadResponse next_ack{200, ""};
    std::string last_get_path;
    std::string last_ack_path;
    std::string last_ack_body;
    int ack_calls = 0;
};

class MockActivationTransport final : public ActivationTransport {
public:
    UploadResponse post_activate(std::string_view path, std::string_view body) override
    {
        last_path = std::string(path);
        last_body = std::string(body);
        ++calls;
        return next_response;
    }

    UploadResponse next_response{};
    std::string last_path;
    std::string last_body;
    int calls = 0;
};

void test_completed_command_log()
{
    MemoryBlobStorage storage;
    CompletedCommandLog log(storage);
    require(log.open() && log.healthy() && log.entries().empty(), "empty command log should open");
    require(log.mark_completed(10) && log.contains(10), "command 10 persisted");
    require(log.mark_completed(10) && log.entries().size() == 1, "mark_completed should be idempotent");

    CompletedCommandLog reloaded(storage);
    require(reloaded.open() && reloaded.contains(10), "command 10 should survive reload");

    for (std::int64_t id = 100; id < 100 + 300; ++id) {
        require(reloaded.mark_completed(id), "log should evict oldest when full");
    }
    require(reloaded.entries().size() == CompletedCommandLog::max_entries, "log size capped at max_entries");
    require(!reloaded.contains(10), "oldest id should be evicted");
    require(reloaded.contains(399), "newest id should remain");

    storage.fail_write = true;
    require(!reloaded.mark_completed(500) && !reloaded.healthy(), "write error must mark log unhealthy");

    storage.data = {99, 0, 0};
    CompletedCommandLog corrupt(storage);
    require(!corrupt.open() && !corrupt.healthy(), "corrupt command log must fail open");
}

void test_remote_delete_and_dedup()
{
    MemoryBlobStorage roster_storage;
    MemberRoster roster(roster_storage);
    require(roster.open(), "open roster");
    require(roster.add_identity({7, 501, "DEMO-01", "示例成员一"}), "add DEMO-01");
    require(roster.activate_face(7, FaceBank::first), "enroll DEMO-01");

    MockFaceStore faces;
    RosterCommandTarget target(roster, faces);
    MemoryBlobStorage cmd_storage;
    CompletedCommandLog log(cmd_storage);
    require(log.open(), "open command log");
    MockCommandTransport transport;

    // 1. Face erase failure -> retry ack, command not marked completed.
    faces.fail_erase = true;
    transport.next_ack = {200, "{\"command_id\":4,\"status\":\"retry\"}"};
    const DeviceCommand cmd4{4, "NEW-91", "DEMO-01", "delete_member"};
    require(process_device_command(cmd4, "NEW-91", log, target, transport) == CommandOutcome::retried,
            "erase failure should send retry ack");
    require(!log.contains(4), "failed erase must not mark command completed");
    require(roster.member_state(7) == MemberState::removal_pending, "member must remain removal_pending");
    require(transport.last_ack_body.find("\"status\":\"retry\"") != std::string::npos, "retry payload expected");

    // 2. Retry succeeds -> face erased, command_id persisted, done ack sent.
    faces.fail_erase = false;
    transport.next_ack = {200, "{\"command_id\":4,\"status\":\"done\"}"};
    require(process_device_command(cmd4, "NEW-91", log, target, transport) == CommandOutcome::done,
            "second attempt should complete");
    require(log.contains(4), "command 4 must be persisted before done");
    require(roster.member_state(7) == MemberState::removed, "member must be removed");

    // 3. Member is re-enrolled later, then duplicate command 4 arrives -> must NOT delete re-enrolled member!
    require(roster.activate_face(7, FaceBank::second), "re-enroll DEMO-01");
    require(roster.member_state(7) == MemberState::active, "re-enrolled member is active");
    const int removes_before = target.remove_calls;
    const int erases_before = faces.erase_calls;
    require(process_device_command(cmd4, "NEW-91", log, target, transport) == CommandOutcome::already_completed,
            "duplicate command 4 must short-circuit");
    require(target.remove_calls == removes_before && faces.erase_calls == erases_before,
            "duplicate command must not touch re-enrolled member");
    require(roster.member_state(7) == MemberState::active, "re-enrolled member must stay active");

    // 4. Unknown local member -> still mark completed and ack done.
    const DeviceCommand cmd5{5, "NEW-91", "NOT-ON-DEVICE", "delete_member"};
    transport.next_ack = {200, "{\"command_id\":5,\"status\":\"done\"}"};
    require(process_device_command(cmd5, "NEW-91", log, target, transport) == CommandOutcome::done,
            "unknown local member should ack done");
    require(log.contains(5), "command 5 should be recorded");

    // 5. Device mismatch -> ignored.
    const DeviceCommand wrong_dev{6, "OTHER-91", "DEMO-01", "delete_member"};
    const int acks_before = transport.ack_calls;
    require(process_device_command(wrong_dev, "NEW-91", log, target, transport) == CommandOutcome::ignored,
            "device mismatch must be ignored");
    require(transport.ack_calls == acks_before, "ignored command must not send ack");

    // 6. Roster sync updates spoken_name, cooldown, volume and adds new remote members.
    int roster_vol = -1;
    int roster_cd = -1;
    const auto parsed_roster = parse_roster_json(
        "{\"members\":[{\"user_id\":\"DEMO-01\",\"name\":\"陈善熙\",\"spoken_name\":\"陈善熙\"},"
        "{\"user_id\":\"DEMO-03\",\"name\":\"示例成员三\",\"spoken_name\":\"\"}],\"voice_volume\":75,\"cooldown_seconds\":5}",
        &roster_vol, &roster_cd);
    require(parsed_roster && parsed_roster->size() == 2 && roster_vol == 75 && roster_cd == 5,
            "roster JSON and settings should parse");
    std::vector<RosterSyncItem> sync_items;
    for (const auto &r : *parsed_roster) {
        sync_items.push_back({r.user_id, r.spoken_name});
    }
    require(roster.sync_from_server(sync_items), "roster sync should succeed");
    require(roster.find(7)->spoken_name == "陈善熙", "DEMO-01 spoken_name updated");
    const auto *added_member = roster.find_by_user_id("DEMO-03");
    require(added_member && added_member->spoken_name == "示例成员三", "DEMO-03 added dynamically");

    // 7. Remote enroll_photo command defers to camera loop and respects completed log.
    const DeviceCommand enroll_cmd{7, "NEW-91", "DEMO-03", "enroll_photo"};
    require(process_device_command(enroll_cmd, "NEW-91", log, target, transport) == CommandOutcome::deferred,
            "enroll_photo should defer to camera loop");
    require(target.enroll_queue_calls == 1 && target.queued_enroll_command_id == 7
                && target.queued_enroll_member_key == added_member->key && !target.queued_enroll_append_angle,
            "queued remote enroll target matches");
    const DeviceCommand angle_cmd{8, "NEW-91", "DEMO-03", "enroll_photo_angle"};
    require(process_device_command(angle_cmd, "NEW-91", log, target, transport) == CommandOutcome::deferred
                && target.queued_enroll_command_id == 8 && target.queued_enroll_append_angle,
            "enroll_photo_angle queues multi-angle enroll cleanly");
    require(log.mark_completed(7), "mark enroll command 7 done");
    transport.next_ack = {200, "{\"command_id\":7,\"status\":\"done\"}"};
    require(process_device_command(enroll_cmd, "NEW-91", log, target, transport) == CommandOutcome::already_completed,
            "duplicate enroll_member must short-circuit");

    // 8. Unauthorized poll.
    transport.next_get = {401, "{\"detail\":\"unauthorized\"}"};
    const auto poll = poll_device_commands("NEW-91", log, target, transport);
    require(!poll.ok && poll.unauthorized, "401 poll must flag unauthorized");
}

void test_activation()
{
    MockActivationTransport transport;
    MemoryCredentialStore store;
    DeviceCredentials saved;

    require(activate_device("", "code", transport, store, saved) == ActivationStatus::invalid_input,
            "empty device_id rejected");
    require(activate_device("NEW-91", "bad code", transport, store, saved) == ActivationStatus::invalid_input,
            "whitespace binding code rejected");
    require(transport.calls == 0, "invalid input must not call transport");

    transport.next_response = {403, "{\"detail\":\"invalid_or_expired_code\"}"};
    require(activate_device("NEW-91", "expired", transport, store, saved) == ActivationStatus::invalid_or_expired_code,
            "403 mapped to invalid_or_expired_code");

    transport.next_response = {200, "{\"device_id\":\"OTHER\",\"token_type\":\"Bearer\",\"device_token\":\"tok-1\"}"};
    require(activate_device("NEW-91", "code-1", transport, store, saved) == ActivationStatus::invalid_reply,
            "mismatched device_id rejected");

    transport.next_response = {200, "{\"device_id\":\"NEW-91\",\"token_type\":\"Bearer\",\"device_token\":\"tok-secret\"}"};
    store.fail_save = true;
    require(activate_device("NEW-91", "code-1", transport, store, saved) == ActivationStatus::storage_error,
            "storage failure must not claim activated");

    transport.next_response = {200, "{\"device_id\":\"NEW-91\",\"token_type\":\"Bearer\",\"device_token\":\"tok-secret\"}"};
    store.fail_save = false;
    require(activate_device("NEW-91", "code-1", transport, store, saved) == ActivationStatus::activated,
            "valid activation succeeds");
    require(saved.device_id == "NEW-91" && saved.device_token == "tok-secret", "returned credentials match");
    DeviceCredentials loaded;
    require(store.load(loaded) == CredentialLoad::found && loaded.device_token == "tok-secret",
            "credentials persisted in store");
}

void test_poll_clock_synchronization()
{
    MockCommandTransport transport;
    MemoryBlobStorage log_store;
    MemoryBlobStorage roster_store;
    CompletedCommandLog log(log_store);
    MemberRoster roster(roster_store);
    MockFaceStore faces;
    require(log.open() && roster.open(), "open log and roster for clock poll test");
    RosterCommandTarget target(roster, faces);
    MemoryClockStore clock_store;
    AttendanceClock clock(clock_store, 7);

    // Server replies with server_time even when command queue is empty.
    transport.next_get = {200, "{\"server_time\":\"2026-12-09T07:00:00.000000Z\",\"commands\":[]}", 1000, 1200};
    const auto poll = poll_device_commands("SIM-91", log, target, transport, &clock, 1500);
    require(poll.ok && poll.clock_synchronized, "poll must synchronize clock from server_time midpoint");
    require(clock_store.has_anchor && clock_store.anchor_boot_id == 7 && clock_store.stored.uptime_ms == 1100,
            "midpoint of HTTP round-trip (1000..1200 -> 1100) must be anchored");

    Event before_poll{7, 7, 1, 500};
    EventTime before_time;
    require(clock.event_time(before_poll, before_time) && before_time.state == TimeState::backfilled
                && before_time.utc_ms == clock_store.stored.utc_ms - 600,
            "pre-poll punch in same boot must become backfilled");

    Event after_poll{7, 7, 2, 2100};
    EventTime after_time;
    require(clock.event_time(after_poll, after_time) && after_time.state == TimeState::synced
                && after_time.utc_ms == clock_store.stored.utc_ms + 1000,
            "post-poll punch in same boot must become synced");
}

class StdioBridge final : public ActivationTransport, public CommandTransport {
public:
    UploadResponse exchange(std::string_view method, std::string_view path, std::string_view body)
    {
        std::cout << method << ' ' << path << '\n' << body << '\n' << std::flush;
        std::string status_line;
        std::string reply_body;
        require(static_cast<bool>(std::getline(std::cin, status_line)), "missing bridge status");
        require(static_cast<bool>(std::getline(std::cin, reply_body)), "missing bridge body");
        return {std::stoi(status_line), std::move(reply_body)};
    }

    UploadResponse post_activate(std::string_view path, std::string_view body) override
    {
        return exchange("ACTIVATE", path, body);
    }

    UploadResponse get_commands(std::string_view path) override
    {
        return exchange("GET", path, "");
    }

    UploadResponse post_command_ack(std::string_view path, std::string_view body) override
    {
        return exchange("ACK", path, body);
    }
};

void run_http_bridge(const fs::path &workdir)
{
    fs::create_directories(workdir);
    StdioBridge bridge;
    FileCredentialStore cred_store(workdir / "credentials.txt");
    FileBlobStorage roster_store(workdir / "roster.bin");
    FileBlobStorage cmd_store(workdir / "commands.bin");

    std::string device_id;
    std::string bad_code;
    std::string valid_code;
    require(static_cast<bool>(std::getline(std::cin, device_id)), "read device_id");
    require(static_cast<bool>(std::getline(std::cin, bad_code)), "read bad_code");
    require(static_cast<bool>(std::getline(std::cin, valid_code)), "read valid_code");

    DeviceCredentials saved;
    require(activate_device(device_id, bad_code, bridge, cred_store, saved) == ActivationStatus::invalid_or_expired_code,
            "bad binding code must fail with 403");
    require(activate_device(device_id, valid_code, bridge, cred_store, saved) == ActivationStatus::activated,
            "valid binding code must activate");

    // Reload from disk to prove persistence.
    DeviceCredentials reloaded_creds;
    require(cred_store.load(reloaded_creds) == CredentialLoad::found && reloaded_creds.device_id == device_id
                && reloaded_creds.device_token == saved.device_token,
            "persisted credentials must reload");
    std::cout << "ACTIVATED " << reloaded_creds.device_token << '\n' << std::flush;

    MemberRoster roster(roster_store);
    require(roster.open(), "open roster");
    require(roster.add_identity({7, 501, "DEMO-01", "示例成员一"}), "add DEMO-01");
    FaceFeatureFiles features(roster, (workdir / "face-").string());
    const float sample[4] = {0.5f, 0.5f, 0.5f, 0.5f};
    require(features.enroll(7, sample, 4), "enroll DEMO-01 feature file");

    CompletedCommandLog cmd_log(cmd_store);
    require(cmd_log.open(), "open command log");
    RosterCommandTarget target(roster, features);

    // First poll: bridge drops the ack reply after local delete+persist, simulating network drop.
    const auto first_poll = poll_device_commands(device_id, cmd_log, target, bridge);
    require(!first_poll.ok && first_poll.transport_error && first_poll.received == 1,
            "dropped ack should report transport error");
    require(roster.member_state(7) == MemberState::removed, "DEMO-01 must be removed locally");
    const auto after_erase = features.recognize(sample, 4);
    require(!after_erase || after_erase->status != RecognitionStatus::matched, "erased face must no longer match");
    require(cmd_log.entries().size() == 1, "command_id must already be persisted");

    // Simulate reboot + re-enrollment of DEMO-01 before server re-delivers the same command_id.
    MemberRoster rebooted_roster(roster_store);
    require(rebooted_roster.open(), "reopen roster");
    FaceFeatureFiles rebooted_features(rebooted_roster, (workdir / "face-").string());
    require(rebooted_features.enroll(7, sample, 4), "re-enroll DEMO-01 after reboot");
    require(rebooted_roster.member_state(7) == MemberState::active, "re-enrolled member active");

    CompletedCommandLog rebooted_log(cmd_store);
    require(rebooted_log.open() && rebooted_log.entries().size() == 1, "command log survives reboot");
    RosterCommandTarget rebooted_target(rebooted_roster, rebooted_features);

    // Second poll: server re-delivers same command_id; firmware acks done WITHOUT deleting re-enrolled DEMO-01!
    const auto second_poll = poll_device_commands(device_id, rebooted_log, rebooted_target, bridge);
    require(second_poll.ok && second_poll.already_completed == 1 && second_poll.completed == 0,
            "second poll must report already_completed");
    require(rebooted_roster.member_state(7) == MemberState::active, "re-enrolled member must survive late duplicate");
    const auto after_reenroll = rebooted_features.recognize(sample, 4);
    require(after_reenroll && after_reenroll->status == RecognitionStatus::matched, "re-enrolled face must still match");

    // Third poll after device disable -> 401 unauthorized.
    const auto third_poll = poll_device_commands(device_id, rebooted_log, rebooted_target, bridge);
    require(!third_poll.ok && third_poll.unauthorized, "disabled device must see 401 unauthorized");

    std::cout << "PASS\n" << std::flush;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc >= 3 && std::string_view(argv[2]) == "--http") {
        run_http_bridge(argv[1]);
        return 0;
    }
    test_completed_command_log();
    test_remote_delete_and_dedup();
    test_activation();
    test_poll_clock_synchronization();
    std::cout << "PASS device v3 protocol tests\n";
    return 0;
}
