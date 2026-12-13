#include "attendance_transfer.hpp"
#include "attendance_terminal.hpp"
#include "file_checkin_feedback.hpp"
#include "file_clock_anchors.hpp"
#include "file_delivery_progress.hpp"
#include "file_flash.hpp"
#include "file_member_removals.hpp"
#include "file_queue_reclaim.hpp"

#include <chrono>
#include <iostream>
#include <limits>
#include <utility>

namespace {

using namespace attendance;
using attendance_test::FileClockAnchors;
using attendance_test::FileDeliveryProgress;
using attendance_test::FileFlash;
using attendance_test::FileMemberRemovals;
using attendance_test::FileQueueReclaim;
using attendance_test::RecordingCheckInFeedback;
using attendance_test::SimulatedFaceRemoval;
using attendance_test::require;

constexpr auto device = "SIM-91";
constexpr auto endpoint = "/api/v1/device/events";
constexpr auto valid_response = R"({"receipts":[{"event_id":"SIM-91-42-1","status":"rejected","reason":"unknown_member"},{"event_id":"SIM-91-42-0","status":"accepted"}],"server_time":"2026-12-06T01:00:00.123456Z","commands":[]})";

class Simulation : public UploadProgressServices {
public:
    std::string member_id(std::uint32_t member_key) override
    {
        switch (member_key) {
        case 1: return "DEMO-01";
        case 2: return "DEMO-02";
        case 99: return "DEMO-UNKNOWN";
        default: return {};
        }
    }

    UploadResponse post_events(std::string_view path, std::string_view body) override
    {
        require(path == endpoint, "use the existing upload route");
        requests.emplace_back(body);
        now_ms += request_duration_ms;
        return reply;
    }

    bool store_delivery(const UploadDelivery &delivery) override
    {
        if (!allow_checkpoint) {
            return false;
        }
        last = delivery;
        return true;
    }

    bool read_cursor(std::size_t &cursor) override
    {
        cursor = last ? last->next_cursor : 0;
        return true;
    }

    std::uint64_t uptime_ms() const override { return now_ms; }

    UploadResponse reply;
    bool allow_checkpoint = true;
    std::optional<UploadDelivery> last;
    std::vector<std::string> requests;
    std::uint64_t now_ms = 0;
    std::uint64_t request_duration_ms = 0;
};

std::optional<UploadStatus> poll_at(UploadRunner &runner, Simulation &services, bool connected,
                                    std::uint64_t uptime_ms)
{
    services.now_ms = uptime_ms;
    return runner.poll(connected, 0);
}

class PersistentSimulation : public Simulation {
public:
    explicit PersistentSimulation(const std::filesystem::path &directory) : progress(directory) {}

    bool read_cursor(std::size_t &cursor) override { return progress.read_cursor(cursor); }

    bool store_delivery(const UploadDelivery &delivery) override
    {
        return progress.save(delivery) && Simulation::store_delivery(delivery);
    }

    FileDeliveryProgress progress;
};

class HttpBridge final : public PersistentSimulation {
public:
    using PersistentSimulation::PersistentSimulation;

    UploadResponse post_events(std::string_view path, std::string_view body) override
    {
        std::cout << "POST " << path << '\n' << body << '\n' << std::flush;
        int status_code;
        std::string response;
        require(static_cast<bool>(std::cin >> status_code), "receive the HTTP status over the bridge");
        std::cin.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
        require(static_cast<bool>(std::getline(std::cin, response)), "receive the HTTP body over the bridge");
        now_ms += request_duration_ms;
        return {status_code, std::move(response)};
    }

};

class IntegrationFaceLookup final : public FaceMemberLookup {
public:
    std::optional<std::uint32_t> member_key(std::uint32_t face_id) const override
    {
        switch (face_id) {
        case 701: return 1;
        case 702: return 2;
        case 799: return 99;
        default: return std::nullopt;
        }
    }
};

std::optional<UploadStatus> poll_at(AttendanceTerminal &terminal, Simulation &services, bool connected,
                                    std::uint64_t uptime_ms)
{
    services.now_ms = uptime_ms;
    const auto result = terminal.poll(connected, 0);
    if (!result) {
        return std::nullopt;
    }
    require(!result->clock_anchor_failed, "persist the clock sample after confirmed delivery");
    return result->status;
}

void require_time_formats()
{
    require(parse_server_time("1970-01-01T00:00:00Z") == 0, "parse the Unix epoch");
    const auto leap_day = parse_server_time("2024-02-29T00:00:00.12Z");
    require(leap_day && parse_server_time("2024-02-29T08:00:00.120999+08:00") == leap_day,
            "normalize offset and fractional milliseconds");
    require(parse_server_time("2026-12-06T01:00:00.123456Z") == 1796518800123LL,
            "parse the service timestamp format exactly");
    for (const auto invalid : {"2025-02-29T00:00:00Z", "2026-12-06T01:00:00",
                              "2026-12-06T01:00:00.Z", "2026-12-06T01:00:00+24:00"}) {
        require(!parse_server_time(invalid), "reject dates without a valid calendar and zone");
    }
}

void require_protocol(const std::filesystem::path &directory)
{
    FileFlash storage(directory / "protocol.bin", 1);
    AttendanceQueue queue(storage, 42);
    Event saved;
    require(queue.append(1, 1250, saved) == QueueStatus::ok, "queue a simulated member event");
    require(queue.append(99, 2000, saved) == QueueStatus::ok, "queue an event with an unknown server member");
    Simulation simulation;
    std::size_t cursor = 0;
    require(upload_pending(queue, cursor, device, simulation) == UploadStatus::no_reply && cursor == 0,
            "no reply keeps original cursor");
    simulation.reply = {401, "{}"};
    require(upload_pending(queue, cursor, device, simulation) == UploadStatus::http_error && cursor == 0,
            "HTTP failure keeps original cursor");

    for (const auto bad_reply : {
             "{}",
             R"({"receipts":[{"event_id":"SIM-91-42-0","status":"accepted"}],"server_time":"2026-12-06T01:00:00Z"})",
             R"({"receipts":[{"event_id":"SIM-91-42-0","status":"accepted"},{"event_id":"SIM-91-42-0","status":"duplicate"}],"server_time":"2026-12-06T01:00:00Z"})",
             R"({"receipts":[{"event_id":"SIM-91-42-0","status":"accepted"},{"event_id":"OTHER","status":"duplicate"}],"server_time":"2026-12-06T01:00:00Z"})",
             R"({"receipts":[{"event_id":"SIM-91-42-0","status":"stored"},{"event_id":"SIM-91-42-1","status":"accepted"}],"server_time":"2026-12-06T01:00:00Z"})",
             R"({"receipts":[{"event_id":"SIM-91-42-0","status":"accepted\u0000garbage"},{"event_id":"SIM-91-42-1","status":"accepted"}],"server_time":"2026-12-06T01:00:00Z"})",
             R"({"receipts":[{"event_id":"SIM-91-42-0","status":"accepted"},{"event_id":"SIM-91-42-1","status":"rejected"}],"server_time":"2026-12-06T01:00:00Z"})"}) {
        simulation.reply = {200, bad_reply};
        require(upload_pending(queue, cursor, device, simulation) == UploadStatus::invalid_reply
                    && cursor == 0 && !simulation.last, "invalid receipts never persist a cursor");
    }
    simulation.reply = {200, valid_response};
    simulation.allow_checkpoint = false;
    require(upload_pending(queue, cursor, device, simulation) == UploadStatus::checkpoint_error
                && cursor == 0 && !simulation.last, "failed local receipt save keeps cursor");
    simulation.allow_checkpoint = true;
    require(upload_pending(queue, cursor, device, simulation) == UploadStatus::progressed && cursor == 2,
            "validated out-of-order receipts advance the cursor after persistence");
    require(simulation.last->receipts[0].status == ReceiptStatus::rejected
                && simulation.last->receipts[0].reason == "unknown_member"
                && simulation.last->receipts[1].status == ReceiptStatus::accepted
                && simulation.last->server_time_ms == 1796518800123LL,
            "persist rejection reason and parsed server time");
    for (const auto &request : simulation.requests) {
        require(request == simulation.requests.front(), "retry sends the same event IDs and payload");
    }
    const auto requests = simulation.requests.size();
    require(upload_pending(queue, cursor, device, simulation) == UploadStatus::idle
                && simulation.requests.size() == requests, "processed events are no longer re-sent");
}

void require_batch_limit(const std::filesystem::path &directory)
{
    FileFlash storage(directory / "batches.bin", 1);
    AttendanceQueue queue(storage, 42);
    Event saved;
    require(queue.append(1, 1250, saved) == QueueStatus::ok && queue.append(2, 1500, saved) == QueueStatus::ok,
            "queue two events for separate requests");
    Simulation simulation;
    std::size_t cursor = 0;
    require(upload_pending(queue, cursor, device, simulation, 101) == UploadStatus::invalid_input,
            "enforce service batch limit");
    simulation.reply = {200, R"({"receipts":[{"event_id":"SIM-91-42-0","status":"accepted"}],"server_time":"2026-12-06T01:00:00Z"})"};
    require(upload_pending(queue, cursor, device, simulation, 1) == UploadStatus::progressed && cursor == 1,
            "acknowledge the selected batch only");
    simulation.reply = {200, R"({"receipts":[{"event_id":"SIM-91-42-1","status":"duplicate"}],"server_time":"2026-12-06T01:00:00Z"})"};
    require(upload_pending(queue, cursor, device, simulation, 1) == UploadStatus::progressed && cursor == 2
                && simulation.last->receipts[0].status == ReceiptStatus::duplicate, "advance after duplicate receipt");
    require(queue.append(3, 2500, saved) == QueueStatus::ok
                && upload_pending(queue, cursor, device, simulation) == UploadStatus::invalid_input
                && cursor == 2 && simulation.requests.size() == 2, "unknown local roster key must be resolved before upload");
}

void require_clock_storage_failure(const std::filesystem::path &directory)
{
    FileFlash storage(directory / "clock-storage-error.bin", 1);
    AttendanceQueue queue(storage, 99);
    Event saved;
    require(queue.append(1, 1250, saved) == QueueStatus::ok, "queue an event with an unreadable clock anchor");
    std::ofstream damaged(directory / "boot-99.anchor");
    damaged << "broken\n";
    damaged.close();
    FileClockAnchors anchors(directory);
    AttendanceClock clock(anchors, 99);
    Simulation simulation;
    std::size_t cursor = 0;
    require(upload_pending(queue, cursor, device, simulation, 16, &clock) == UploadStatus::clock_error
                && cursor == 0 && simulation.requests.empty() && !simulation.last,
            "clock storage error cannot upload a downgraded event or move its cursor");
}

void require_retry_progress(const std::filesystem::path &directory)
{
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto folder = directory / std::to_string(nonce);
    std::filesystem::create_directories(folder);
    const auto image = folder / "retry.bin";
    Event saved;
    {
        FileFlash storage(image, 1);
        AttendanceQueue queue(storage, 42);
        PersistentSimulation services(folder);
        UploadRunner runner(queue, device, services);
        require(queue.append(1, 50, saved) == QueueStatus::ok && queue.append(99, 70, saved) == QueueStatus::ok,
                "check-ins continue while offline");
        require(!poll_at(runner, services, false, 80) && services.requests.empty(), "offline runner sends nothing");
        services.request_duration_ms = 1600;
        require(poll_at(runner, services, true, 100) == UploadStatus::no_reply && services.requests.size() == 1,
                "restore link and attempt queued events");
        services.request_duration_ms = 0;
        require(!poll_at(runner, services, true, 2699), "backoff starts at the end of a slow request");

        services.reply = {200, valid_response};
        services.progress.next_failure = FileDeliveryProgress::Failure::before_commit;
        require(poll_at(runner, services, true, 2700) == UploadStatus::checkpoint_error && !services.last,
                "interrupted checkpoint does not report progress");
        std::size_t cursor = 77;
        require(services.read_cursor(cursor) && cursor == 0, "ignore an unpublished checkpoint file");
        require(!poll_at(runner, services, false, 2800), "pause again when the link drops");
        services.progress.next_failure = FileDeliveryProgress::Failure::after_commit;
        require(poll_at(runner, services, true, 2801) == UploadStatus::checkpoint_error,
                "a saved checkpoint may report an uncertain result");
        require(services.requests.size() == 3 && services.requests[0] == services.requests[1]
                    && services.requests[1] == services.requests[2], "every retry before a confirmed checkpoint uses the same events");
        require(services.read_cursor(cursor) && cursor == 2, "read back the checkpoint that did commit");
    }

    FileFlash reopened(image, 1, false);
    AttendanceQueue queue(reopened, 43);
    PersistentSimulation restarted(folder);
    UploadRunner runner(queue, device, restarted);
    require(poll_at(runner, restarted, true, 0) == UploadStatus::idle && restarted.requests.empty(),
            "restarted runner does not send events covered by the durable cursor");
    require(queue.append(2, 500, saved) == QueueStatus::ok, "append a new boot event");
    restarted.reply = {200, R"({"receipts":[{"event_id":"SIM-91-43-0","status":"accepted"}],"server_time":"2026-12-06T01:00:00Z"})"};
    require(poll_at(runner, restarted, true, 500) == UploadStatus::progressed && restarted.requests.size() == 1,
            "after restart only newly queued data is sent");
    std::ifstream log(folder / "delivery-2.txt");
    std::string line;
    while (std::getline(log, line) && line != "SIM-91-42-1\t2\tunknown_member") {
    }
    require(line == "SIM-91-42-1\t2\tunknown_member", "rejection reason survives the next checkpoint and restart");
    std::cout << "PASS automatic retry, interrupted checkpoints and restart from durable cursor\n";
}

void require_reclaim_after_durable_receipts(const std::filesystem::path &directory)
{
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto folder = directory / ("reclaim-" + std::to_string(nonce));
    std::filesystem::create_directories(folder);
    FileFlash flash(folder / "queue.bin", 2);
    FileQueueReclaim storage(folder / "queue.state");
    AttendanceQueue queue(flash, 42, 0, &storage);
    PersistentSimulation services(folder);
    UploadRunner runner(queue, device, services, nullptr, 1);
    Event saved;
    for (std::uint32_t index = 0; index < 86; ++index) {
        require(queue.append(index == 84 ? 99 : 1, index, saved) == QueueStatus::ok,
                "prepare a full sector with one final unsettled event");
    }
    require(services.progress.save({84, 1796518800123LL, {}}), "setup a cursor covering all but the last slot");
    services.reply = {200, R"({"receipts":[{"event_id":"SIM-91-42-84","status":"rejected","reason":"unknown_member"}],"server_time":"2026-12-06T01:00:00Z"})"};
    services.progress.next_failure = FileDeliveryProgress::Failure::before_commit;
    require(poll_at(runner, services, true, 100) == UploadStatus::checkpoint_error && flash.erase_calls == 0,
            "a server receipt by itself is insufficient to erase local events");
    require(poll_at(runner, services, true, 1100) == UploadStatus::progressed && flash.erase_calls == 1,
            "the sector is reclaimed only after the full cursor and rejection are stored");
    std::size_t cursor = 0;
    require(services.read_cursor(cursor) && cursor == 85 && queue.next(cursor, saved) == QueueStatus::ok
                && saved.sequence == 85, "the following pending event is preserved");
    std::ifstream log(folder / "delivery-85.txt");
    std::string line;
    while (std::getline(log, line) && line != "SIM-91-42-84\t2\tunknown_member") {
    }
    require(line == "SIM-91-42-84\t2\tunknown_member", "rejection reason stays available after flash reclaim");
    std::cout << "PASS reclaim is gated by persisted delivery progress and rejection reason\n";
}

void require_clock_http(const std::filesystem::path &directory, std::int64_t server_time_ms)
{
    std::filesystem::create_directories(directory);
    const auto image = directory / "events.bin";
    Event saved;
    {
        FileFlash storage(image, 1);
        AttendanceQueue queue(storage, 44);
        require(queue.append(1, 1000, saved) == QueueStatus::ok, "save an event from a boot that never syncs");
    }
    {
        FileFlash storage(image, 1, false);
        FileClockAnchors store(directory);
        AttendanceQueue queue(storage, 45);
        AttendanceClock clock(store, 45);
        require(queue.append(1, 1000, saved) == QueueStatus::ok, "save an event before the boot syncs");
        require(clock.synchronize(3000, server_time_ms), "save a clock anchor from actual HTTP server_time");
        require(queue.append(2, 4200, saved) == QueueStatus::ok, "save an event after the boot syncs");
    }

    FileFlash reopened(image, 1, false);
    FileClockAnchors persisted(directory);
    AttendanceQueue queue(reopened, 46);
    AttendanceClock clock(persisted, 46);
    require(clock.synchronize(500, server_time_ms + 60000), "set a distinct anchor for the restarted device");
    HttpBridge bridge(directory);
    std::size_t cursor = 0;
    require(upload_pending(queue, cursor, device, bridge, 16, &clock) == UploadStatus::progressed
                && cursor == 3 && bridge.last && bridge.last->receipts.size() == 3,
            "upload all three timestamp states after reopening the queue and clock storage");
    for (const auto &receipt : bridge.last->receipts) {
        require(receipt.status == ReceiptStatus::accepted, "the real service accepts all three timestamp states");
    }
}

void require_http(const std::filesystem::path &directory)
{
    const auto image = directory / "http.bin";
    const auto member_directory = directory / "http-members";
    FileClockAnchors anchors(directory);
    IntegrationFaceLookup lookup;
    const FaceObservation first_face{RecognitionStatus::matched, 701};
    {
        FileFlash storage(image, 1);
        AttendanceQueue queue(storage, 42);
        RecordingCheckInFeedback feedback(image);
        FileMemberRemovals members(member_directory);
        SimulatedFaceRemoval faces(members);
        AttendanceClock clock(anchors, 42);
        HttpBridge bridge(directory);
        AttendanceTerminal terminal(queue, members, lookup, faces, feedback, device, bridge, clock);
        require(terminal.check_in({RecognitionStatus::matched, 1}, 1000) == CheckInStatus::invalid_input,
                "the terminal never interprets a model ID as the stable member key");
        require(terminal.check_in(first_face, 1250) == CheckInStatus::recorded
                    && terminal.check_in(first_face, 1750) == CheckInStatus::repeated,
                "save the last valid event for the first member");
        require(terminal.remove(1) == MemberRemoval::removed
                    && terminal.check_in(first_face, 32000) == CheckInStatus::member_disabled,
                "disable the member locally before reconnecting and keep their saved event");
        require(terminal.check_in({RecognitionStatus::matched, 799}, 33000) == CheckInStatus::recorded,
                "retain the independent unknown-member server rejection case");
        require(!poll_at(terminal, bridge, false, 33100), "do not send events while offline");
    }
    {
        FileFlash storage(image, 1, false);
        AttendanceQueue queue(storage, 43);
        FileMemberRemovals members(member_directory);
        SimulatedFaceRemoval faces(members);
        RecordingCheckInFeedback feedback(image);
        AttendanceClock clock(anchors, 43);
        HttpBridge bridge(directory);
        AttendanceTerminal terminal(queue, members, lookup, faces, feedback, device, bridge, clock);
        require(terminal.check_in(first_face, 10) == CheckInStatus::member_disabled,
                "disabled member remains disabled after reboot");
        require(!poll_at(terminal, bridge, false, 20), "restart offline before reconnecting");
        require(poll_at(terminal, bridge, true, 100) == UploadStatus::no_reply && !bridge.last,
                "lost HTTP reply does not confirm delivery");
        std::optional<ClockAnchor> anchor;
        require(anchors.read(43, anchor) && !anchor, "a lost receipt cannot publish a clock sample");
        require(!poll_at(terminal, bridge, true, 1099), "the real HTTP client waits for its retry deadline");
    }

    FileFlash storage(image, 1, false);
    AttendanceQueue queue(storage, 43);
    FileMemberRemovals members(member_directory);
    SimulatedFaceRemoval faces(members);
    RecordingCheckInFeedback feedback(image);
    AttendanceClock clock(anchors, 43);
    HttpBridge bridge(directory);
    bridge.request_duration_ms = 80;
    AttendanceTerminal terminal(queue, members, lookup, faces, feedback, device, bridge, clock);
    require(poll_at(terminal, bridge, true, 1100) == UploadStatus::progressed && bridge.last && bridge.last->next_cursor == 2,
            "retry the same stored events after reopening the upload session");
    require(bridge.last->receipts[0].status == ReceiptStatus::duplicate
                && bridge.last->receipts[1].status == ReceiptStatus::rejected
                && bridge.last->receipts[1].reason == "unknown_member",
            "real service returns duplicate and rejection, both tracked with distinct outcomes");
    std::optional<ClockAnchor> anchor;
    require(anchors.read(43, anchor) && anchor && anchor->uptime_ms == 1140
                && anchor->utc_ms == bridge.last->server_time_ms,
            "the unified terminal persists the valid receipt at the HTTP midpoint");
    AttendanceTerminal restarted(queue, members, lookup, faces, feedback, device, bridge, clock);
    require(restarted.check_in({RecognitionStatus::matched, 702}, 3000) == CheckInStatus::recorded
                && poll_at(restarted, bridge, true, 3000) == UploadStatus::progressed && bridge.last->next_cursor == 3
                && bridge.last->receipts[0].status == ReceiptStatus::accepted,
            "a restarted runner loads the last cursor and sends only the newer valid event");
    require(poll_at(restarted, bridge, true, 3100) == UploadStatus::idle,
            "all batch results accounted for after local checkpoint");
    require_clock_http(directory / "clock", bridge.last->server_time_ms);
    std::cout << "PASS\n" << std::flush;
}

} // namespace

int main(int argc, char **argv)
{
    try {
        require(argc == 2 || (argc == 3 && std::string_view(argv[2]) == "--http"), "supply a test directory");
        const std::filesystem::path directory(argv[1]);
        std::filesystem::create_directories(directory);
        if (argc == 3) {
            require_http(directory);
        } else {
            require_time_formats();
            require_protocol(directory);
            require_batch_limit(directory);
            require_clock_storage_failure(directory);
            require_retry_progress(directory);
            require_reclaim_after_durable_receipts(directory);
            std::cout << "PASS protocol, strict receipts, checkpoint failures, batching and server time\n";
        }
    } catch (const std::exception &error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
