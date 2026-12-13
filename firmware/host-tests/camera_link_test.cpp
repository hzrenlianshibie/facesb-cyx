#include "attendance_terminal.hpp"
#include "automatic_checkin.hpp"
#include "device_setup.hpp"
#include "file_checkin_feedback.hpp"
#include "file_clock_anchors.hpp"
#include "file_flash.hpp"

#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace attendance;
using attendance_test::FileClockAnchors;
using attendance_test::FileFlash;
using attendance_test::RecordingCheckInFeedback;
using attendance_test::require;

constexpr auto device_id = "SIM-91";
constexpr FaceObservation first{RecognitionStatus::matched, 501};
constexpr FaceObservation second{RecognitionStatus::matched, 502};
const WifiProfile saved_network{"Test-Net-1", "test-only-01"};
const WifiProfile replacement_network{"Test-Net-2", "test-only-02"};

class Roster final : public MemberRemovalStore, public FaceMemberLookup, public MemberFaceStore {
public:
    MemberState member_state(std::uint32_t key) override
    {
        return key == 7 || key == 8 ? MemberState::active : MemberState::unknown;
    }

    bool save_removal_state(std::uint32_t, MemberState) override { return true; }

    std::optional<std::uint32_t> member_key(std::uint32_t face_id) const override
    {
        switch (face_id) {
        case 501: return 7;
        case 502: return 8;
        default: return std::nullopt;
        }
    }

    bool erase_member_face(std::uint32_t) override { return true; }
};

class UnusedMembers final : public LocalMemberActions {
public:
    MemberActionResult perform(MemberAction, std::uint32_t) override { return MemberActionResult::not_found; }
};

class MemoryProfiles final : public WifiProfileStore {
public:
    WifiProfileLoad load(WifiProfile &profile) override
    {
        if (!saved) {
            return WifiProfileLoad::missing;
        }
        profile = *saved;
        return WifiProfileLoad::found;
    }

    bool save(const WifiProfile &profile) override
    {
        saved = profile;
        return true;
    }

    std::optional<WifiProfile> saved;
};

struct Connection {
    WifiProfile profile;
    std::uint64_t attempt = 0;
};

class SimulatedStation final : public WifiStation {
public:
    bool connect(const WifiProfile &profile, std::uint64_t attempt) override
    {
        connections.push_back({profile, attempt});
        return true;
    }

    void stop() override { ++stops; }

    std::uint64_t latest_attempt(const WifiProfile &expected) const
    {
        require(!connections.empty() && connections.back().profile.ssid == expected.ssid
                    && connections.back().profile.password == expected.password,
                "station tried the expected profile");
        return connections.back().attempt;
    }

    std::vector<Connection> connections;
    int stops = 0;
};

class SlowUpload final : public UploadProgressServices {
public:
    explicit SlowUpload(std::uint64_t delay_ms) : delay_ms_(delay_ms) {}

    std::string member_id(std::uint32_t member_key) override
    {
        switch (member_key) {
        case 7: return "DEMO-01";
        case 8: return "DEMO-02";
        default: return {};
        }
    }

    UploadResponse post_events(std::string_view, std::string_view) override
    {
        require(false, "camera upload must not wait inside the sampling call");
        return {};
    }

    bool store_delivery(const UploadDelivery &delivery) override
    {
        last = delivery;
        return true;
    }

    bool read_cursor(std::size_t &cursor) override
    {
        cursor = last ? last->next_cursor : 0;
        return true;
    }

    std::uint64_t uptime_ms() const override { return now_ms; }
    bool defer_post() const override { return true; }

    bool begin_post(std::string_view path, std::string_view body) override
    {
        require(path == upload_events_path && !waiting, "start one deferred upload");
        requests.emplace_back(body);
        started_ms = now_ms;
        // The socket returns after delay_ms_, and the sampling loop notices it one 50 ms turn later.
        available_at = now_ms + delay_ms_ + 50;
        waiting = true;
        return true;
    }

    std::optional<UploadResponse> poll_post() override
    {
        if (!waiting || now_ms < available_at) {
            return std::nullopt;
        }
        waiting = false;
        UploadResponse response = reply_for(requests.back());
        response.started_uptime_ms = started_ms;
        response.finished_uptime_ms = started_ms + delay_ms_;
        return response;
    }

    UploadResponse reply_for(const std::string &body) const
    {
        if (withhold_reply) {
            return {};
        }
        std::string receipts;
        for (const auto *id : {"SIM-91-78-0", "SIM-91-78-1"}) {
            if (body.find(id) != std::string::npos) {
                if (!receipts.empty()) {
                    receipts += ',';
                }
                receipts += std::string(R"({"event_id":")") + id + R"(","status":"accepted"})";
            }
        }
        const auto *time = body.find("SIM-91-78-1") != std::string::npos
            ? "2026-12-06T01:00:01Z" : "2026-12-06T01:00:00Z";
        return {200, std::string(R"({"receipts":[)") + receipts + R"(],"server_time":")" + time + R"("})"};
    }

    std::uint64_t now_ms = 0;
    std::uint64_t delay_ms_ = 0;
    std::uint64_t started_ms = 0;
    std::uint64_t available_at = 0;
    bool waiting = false;
    bool withhold_reply = false;
    std::optional<UploadDelivery> last;
    std::vector<std::string> requests;
};

class Link {
public:
    Link(const std::filesystem::path &image, const std::filesystem::path &anchor_directory, std::uint32_t boot_id,
         std::uint64_t reply_delay_ms)
        : storage(image, 1), queue(storage, boot_id), anchors(anchor_directory), clock(this->anchors, boot_id),
          feedback(image), services(reply_delay_ms),
          terminal(queue, roster, roster, roster, feedback, device_id, services, clock)
    {
        std::filesystem::create_directories(anchor_directory);
    }

    int recorded() const
    {
        int count = 0;
        for (const auto &notice : feedback.notices) {
            count += notice.status == CheckInStatus::recorded;
        }
        return count;
    }

    FileFlash storage;
    AttendanceQueue queue;
    FileClockAnchors anchors;
    AttendanceClock clock;
    RecordingCheckInFeedback feedback;
    Roster roster;
    SlowUpload services;
    AttendanceTerminal terminal;
    AutomaticCheckIn automatic;
};

void sample(Link &link, DeviceSetup *setup, std::uint64_t time, FaceObservation observation, bool endpoint)
{
    link.services.now_ms = time;
    require(link.automatic.capture_due(time), "scheduled frame is sampled");
    if (const auto check_in = link.automatic.observe(observation)) {
        link.terminal.check_in(*check_in, time);
    }
    if (setup) {
        setup->poll(time);
    }
    const bool online = !setup || setup->wifi_state() == WifiState::online;
    link.terminal.poll(online && endpoint, 0);
}

void test_offline_without_profile(const std::filesystem::path &root)
{
    MemoryProfiles store;
    SimulatedStation station;
    UnusedMembers members;
    DeviceSetup setup(store, station, members);
    setup.start(0);
    Link link(root / "offline.bin", root / "offline-clock", 11, 4000);
    require(setup.wifi_state() == WifiState::unconfigured && station.connections.empty(),
            "a boot with no saved profile stays offline");
    sample(link, &setup, 0, first, true);
    sample(link, &setup, 400, first, true);
    require(link.recorded() == 1 && link.services.requests.empty(),
            "offline automatic check-in is stored before any upload");
    std::cout << "PASS unconfigured boot still records an automatic check-in\n";
}

void test_saved_profile_reconnects_before_upload(const std::filesystem::path &root)
{
    MemoryProfiles store;
    store.saved = saved_network;
    SimulatedStation station;
    UnusedMembers members;
    DeviceSetup setup(store, station, members);
    setup.start(0);
    const auto boot_attempt = station.latest_attempt(saved_network);
    Link link(root / "reconnect.bin", root / "reconnect-clock", 12, 4000);
    sample(link, &setup, 0, first, true);
    sample(link, &setup, 400, first, true);
    require(setup.wifi_state() == WifiState::connecting && link.recorded() == 1 && link.services.requests.empty(),
            "check-in is stored while the saved profile is still reconnecting");
    setup.on_wifi_event(boot_attempt, WifiEvent::got_ip, 500);
    link.services.now_ms = 500;
    require(setup.wifi_state() == WifiState::online, "the saved profile reconnects on boot");
    require(!link.terminal.poll(true, 0) && link.services.requests.size() == 1,
            "upload starts only after the saved network is online");
    std::cout << "PASS saved profile reconnects and queued check-ins upload after the link returns\n";
}

void test_failed_change_restores_saved_profile(const std::filesystem::path &root)
{
    MemoryProfiles store;
    store.saved = saved_network;
    SimulatedStation station;
    UnusedMembers members;
    DeviceSetup setup(store, station, members);
    setup.start(0);
    setup.on_wifi_event(station.latest_attempt(saved_network), WifiEvent::got_ip, 1);
    setup.open_management(2);
    require(setup.configure_wifi(replacement_network, 3) == WifiRequest::accepted, "try a replacement network");
    Link link(root / "rollback.bin", root / "rollback-clock", 13, 4000);
    sample(link, &setup, 1000, first, true);
    sample(link, &setup, 1400, first, true);
    require(link.recorded() == 1 && link.services.requests.empty() && setup.wifi_state() == WifiState::connecting,
            "a new check-in is stored while the replacement has not connected");
    const auto timed_out = 3 + DeviceSetup::connect_timeout_ms;
    setup.poll(timed_out);
    require(setup.wifi_change() == WifiChange::connection_failed && setup.wifi_state() == WifiState::waiting_retry,
            "a failed replacement does not replace the saved profile");
    const auto resumed = timed_out + DeviceSetup::retry_delay_ms;
    setup.poll(resumed);
    require(station.latest_attempt(saved_network) != 0 && station.connections.back().profile.ssid == saved_network.ssid,
            "the device resumes the previously saved network");
    std::cout << "PASS failed network change restores the saved profile without dropping the check-in\n";
}

void test_slow_reply_keeps_sampling(const std::filesystem::path &root, bool withhold_reply)
{
    Link link(root / (withhold_reply ? "timeout.bin" : "slow.bin"), root / (withhold_reply ? "timeout-clock" : "slow-clock"),
              78, 4000);
    link.services.withhold_reply = withhold_reply;
    int samples_while_waiting = 0;
    bool waiting = false;
    std::optional<TerminalUploadResult> completed;
    std::uint64_t completed_at = 0;
    for (std::uint64_t time = 0; time <= 4800; time += 50) {
        link.services.now_ms = time;
        if (link.automatic.capture_due(time)) {
            if (waiting && !completed) {
                ++samples_while_waiting;
            }
            const FaceObservation observation = time <= 400 ? first : time <= 1200 ? second : first;
            if (const auto check_in = link.automatic.observe(observation)) {
                link.terminal.check_in(*check_in, time);
            }
        }
        const auto result = link.terminal.poll(true, 0);
        if (!waiting && !link.services.requests.empty()) {
            waiting = true;
            require(time == 400 && link.recorded() == 1 && !result, "the first visit starts one upload and returns to sampling");
        }
        if (result && result->status != UploadStatus::idle) {
            require(!completed && time == 4450, "the reply is observed on a later sampling turn");
            completed = result;
            completed_at = time;
            break;
        }
    }
    require(waiting && completed && samples_while_waiting == 10, "sampling continues on every interval while the reply is outstanding");
    require(link.recorded() == 2 && completed_at == 4450, "the second person is stored before the first reply arrives");
    require(link.services.requests[0].find("SIM-91-78-0") != std::string::npos
                && link.services.requests[0].find("SIM-91-78-1") == std::string::npos,
            "the in-flight batch stays the snapshot taken when the request started");
    std::size_t cursor = 0;
    Event event;
    require(link.queue.next(cursor, event) == QueueStatus::ok && event.member_key == 7 && event.sequence == 0,
            "read the first stored visit");
    require(link.queue.next(cursor, event) == QueueStatus::ok && event.member_key == 8 && event.sequence == 1
                && event.uptime_ms == 1200,
            "read the visit stored during the wait");
    require(link.queue.next(cursor, event) == QueueStatus::end, "no extra visit is stored");

    if (withhold_reply) {
        require(completed->status == UploadStatus::no_reply && !link.services.last, "a timeout leaves the cursor unchanged");
        link.services.now_ms = 5449;
        require(!link.terminal.poll(true, 0) && link.services.requests.size() == 1,
                "backoff starts when the timed-out reply is observed");
        std::cout << "PASS upload timeout keeps sampling and retains both stored visits\n";
        return;
    }

    require(completed->status == UploadStatus::progressed && link.services.last && link.services.last->next_cursor == 1,
            "the first reply publishes only the batch that was already sent");
    std::optional<ClockAnchor> anchor;
    const auto server_time = parse_server_time("2026-12-06T01:00:00Z");
    require(server_time && link.anchors.read(78, anchor) && anchor && anchor->uptime_ms == 2400
                && anchor->utc_ms == *server_time,
            "the clock anchor uses the HTTP round-trip midpoint, not the later sampling turn");
    link.services.now_ms = 4500;
    require(!link.terminal.poll(true, 0) && link.services.requests.size() == 2
                && link.services.requests[1].find("SIM-91-78-1") != std::string::npos,
            "the visit stored during the wait is sent after the first reply");
    std::cout << "PASS slow upload keeps sampling, stores the next visit, and anchors the clock at the HTTP midpoint\n";
}

void test_network_switch_during_upload(const std::filesystem::path &root)
{
    MemoryProfiles store;
    store.saved = saved_network;
    SimulatedStation station;
    UnusedMembers members;
    DeviceSetup setup(store, station, members);
    setup.start(0);
    setup.on_wifi_event(station.latest_attempt(saved_network), WifiEvent::got_ip, 0);
    Link link(root / "switch-pending.bin", root / "switch-pending-clock", 78, 4000);
    sample(link, &setup, 0, first, true);
    sample(link, &setup, 400, first, true);
    require(link.services.requests.size() == 1, "first check-in is on the wire");
    setup.open_management(500);
    require(setup.configure_wifi(replacement_network, 500) == WifiRequest::accepted, "switch network during a pending upload");
    const auto replacement_attempt = station.latest_attempt(replacement_network);
    sample(link, &setup, 800, second, true);
    sample(link, &setup, 1200, second, true);
    setup.on_wifi_event(replacement_attempt, WifiEvent::disconnected, 1400);
    link.services.now_ms = 4450;
    const auto received = link.terminal.poll(false, 0);
    require(received && received->status == UploadStatus::progressed && link.recorded() == 2
                && link.services.last->next_cursor == 1,
            "a valid in-flight receipt confirms only the first visit while the link is down");
    setup.poll(6400);
    setup.on_wifi_event(station.latest_attempt(saved_network), WifiEvent::got_ip, 6401);
    link.services.now_ms = 6401;
    require(setup.wifi_state() == WifiState::online && !link.terminal.poll(true, 0)
                && link.services.requests.size() == 2
                && link.services.requests.back().find("SIM-91-78-0") == std::string::npos
                && link.services.requests.back().find("SIM-91-78-1") != std::string::npos,
            "fallback to saved Wi-Fi sends the unconfirmed second visit only");
    link.services.now_ms = 10451;
    const auto finished = link.terminal.poll(true, 0);
    require(finished && finished->status == UploadStatus::progressed && link.services.last->next_cursor == 2,
            "both original visit identities finish after the network switch");
    std::cout << "PASS Wi-Fi replacement failure during upload preserves the pending snapshot and both visit identities\n";
}

void test_drop_and_reconnect_during_timeout(const std::filesystem::path &root)
{
    Link link(root / "timeout-reconnect.bin", root / "timeout-reconnect-clock", 78, 4000);
    link.services.withhold_reply = true;
    sample(link, nullptr, 0, first, true);
    sample(link, nullptr, 400, first, true);
    sample(link, nullptr, 800, second, false);
    sample(link, nullptr, 1200, second, false);
    link.services.now_ms = 4450;
    const auto timed_out = link.terminal.poll(false, 0);
    require(timed_out && timed_out->status == UploadStatus::no_reply && !link.services.last && link.recorded() == 2,
            "disconnect and timeout leave both visits unconfirmed");
    link.services.now_ms = 5450;
    require(!link.terminal.poll(false, 0) && link.services.requests.size() == 1, "no retry while offline");
    link.services.withhold_reply = false;
    link.services.now_ms = 6000;
    require(!link.terminal.poll(true, 0) && link.services.requests.size() == 2
                && link.services.requests.back().find("SIM-91-78-0") != std::string::npos
                && link.services.requests.back().find("SIM-91-78-1") != std::string::npos,
            "reconnect retries the original first ID and the later pending visit");
    link.services.now_ms = 10050;
    const auto completed = link.terminal.poll(true, 0);
    require(completed && completed->status == UploadStatus::progressed && link.services.last->next_cursor == 2,
            "the complete retry receipt confirms both retained visits");
    std::cout << "PASS disconnect, timeout and reconnect retain and resend both original event IDs\n";
}

} // namespace

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "expected a simulation directory");
        const std::filesystem::path root(argv[1]);
        std::filesystem::create_directories(root);
        test_offline_without_profile(root);
        test_saved_profile_reconnects_before_upload(root);
        test_failed_change_restores_saved_profile(root);
        test_slow_reply_keeps_sampling(root, false);
        test_slow_reply_keeps_sampling(root, true);
        test_network_switch_during_upload(root);
        test_drop_and_reconnect_during_timeout(root);
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
