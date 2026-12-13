#include "attendance_terminal.hpp"
#include "automatic_checkin.hpp"
#include "face_feature_files.hpp"
#include "file_clock_anchors.hpp"
#include "file_flash.hpp"
#include "member_roster.hpp"

#include "cJSON.h"

#include <array>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <string>

namespace {
using namespace attendance;
using namespace attendance_test;
constexpr std::size_t sectors = 8; // Force multiple physical wraps without a long-running CI job.
constexpr std::uint64_t hour = 3600000;
constexpr std::uint64_t day = 24 * hour;
constexpr auto device_id = "SIM-SOAK-91";

std::string identity(std::uint32_t key) { return "SIM-MEMBER-" + std::to_string(key); }
std::string event_id(const Event &event)
{
    return std::string(device_id) + '-' + std::to_string(event.boot_id) + '-' + std::to_string(event.sequence);
}

class DiskRoster final : public MemberRosterStorage {
public:
    explicit DiskRoster(std::filesystem::path path) : path_(std::move(path)) {}
    bool read(std::vector<std::uint8_t> &bytes) override
    {
        bytes.clear();
        if (!std::filesystem::exists(path_)) return true;
        bytes.resize(std::filesystem::file_size(path_));
        std::ifstream file(path_, std::ios::binary);
        return static_cast<bool>(file.read(reinterpret_cast<char *>(bytes.data()), bytes.size()));
    }
    bool write(const std::vector<std::uint8_t> &bytes) override
    {
        std::ofstream file(path_, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        file.close();
        return file.good();
    }
private:
    std::filesystem::path path_;
};

class Progress final : public QueueReclaimStore {
public:
    explicit Progress(const std::filesystem::path &root) : root_(root) {}
    bool read(QueueReclaimState &state) override
    {
        state = {};
        const auto path = root_ / "reclaim.txt";
        if (!std::filesystem::exists(path)) return true;
        std::ifstream file(path);
        return static_cast<bool>(file >> state.first_slot >> state.erase_pending);
    }
    bool write(const QueueReclaimState &state) override
    {
        std::ofstream file(root_ / "reclaim.txt", std::ios::trunc);
        file << state.first_slot << ' ' << state.erase_pending << '\n';
        file.close();
        return file.good();
    }
    bool cursor(std::size_t &value) const
    {
        value = 0;
        const auto path = root_ / "cursor.txt";
        if (!std::filesystem::exists(path)) return true;
        std::ifstream file(path);
        return static_cast<bool>(file >> value);
    }
    bool save(std::size_t value)
    {
        std::ofstream file(root_ / "cursor.txt", std::ios::trunc);
        file << value << '\n';
        file.close();
        return file.good();
    }
private:
    std::filesystem::path root_;
};

struct Oracle {
    std::map<std::string, Event> expected;
    std::map<std::string, std::string> received;
    std::array<unsigned, 17> per_member{};
    std::size_t repeated = 0;
    std::size_t requests = 0;
    std::size_t duplicate_receipts = 0;
    std::size_t lost_replies = 0;
    std::size_t delivery_calls = 0;
    std::size_t checkpoint_failures = 0;
    std::size_t reboots = 0;
};

class Feedback final : public CheckInFeedback {
public:
    explicit Feedback(Oracle &oracle) : oracle_(oracle) {}
    void notify(const CheckInNotice &notice) override
    {
        if (notice.status == CheckInStatus::recorded) {
            require(notice.event && notice.event->member_key == notice.member_key, "saved event belongs to the observed member");
            require(oracle_.expected.emplace(event_id(*notice.event), *notice.event).second, "event ID is unique across device boots");
            ++oracle_.per_member.at(notice.member_key - 1);
        } else {
            require(notice.status == CheckInStatus::repeated && !notice.event, "only the planned cooldown retries are rejected");
            ++oracle_.repeated;
        }
    }
private:
    Oracle &oracle_;
};

class Server final : public UploadProgressServices {
public:
    Server(MemberRoster &roster, Progress &progress, Oracle &oracle)
        : roster_(roster), progress_(progress), oracle_(oracle) {}
    std::string member_id(std::uint32_t key) override { return std::string(roster_.upload_id(key)); }
    bool read_cursor(std::size_t &cursor) override { return progress_.cursor(cursor); }
    std::uint64_t uptime_ms() const override { return now; }
    bool defer_post() const override { return true; }
    UploadResponse post_events(std::string_view, std::string_view) override
    {
        require(false, "soak simulation uses asynchronous upload");
        return {};
    }
    bool begin_post(std::string_view path, std::string_view body) override
    {
        require(path == upload_events_path && !pending_, "one pending batch on the existing upload route");
        ++oracle_.requests;
        const auto input = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>(
            cJSON_ParseWithLength(body.data(), body.size()), cJSON_Delete);
        require(static_cast<bool>(input), "parse actual firmware upload JSON");
        const auto *events = cJSON_GetObjectItemCaseSensitive(input.get(), "events");
        require(cJSON_IsArray(events) && cJSON_GetArraySize(events) > 0, "nonempty firmware batch");
        std::string receipts;
        const cJSON *item = nullptr;
        cJSON_ArrayForEach(item, events) {
            const auto *id = cJSON_GetObjectItemCaseSensitive(item, "event_id");
            const auto *user = cJSON_GetObjectItemCaseSensitive(item, "user_id");
            const auto *device = cJSON_GetObjectItemCaseSensitive(item, "device_id");
            const auto *uptime = cJSON_GetObjectItemCaseSensitive(item, "uptime_ms");
            require(cJSON_IsString(id) && cJSON_IsString(user) && cJSON_IsString(device)
                        && std::string(device->valuestring) == device_id && cJSON_IsNumber(uptime), "upload identity fields");
            const auto found = oracle_.expected.find(id->valuestring);
            require(found != oracle_.expected.end() && user->valuestring == identity(found->second.member_key)
                        && uptime->valuedouble == static_cast<double>(found->second.uptime_ms),
                    "every wire event retains its original ID, uptime and member");
            const bool inserted = oracle_.received.emplace(id->valuestring, user->valuestring).second;
            oracle_.duplicate_receipts += !inserted;
            if (!receipts.empty()) receipts += ',';
            receipts += std::string("{\"event_id\":\"") + id->valuestring + "\",\"status\":\""
                        + (inserted ? "accepted" : "duplicate") + "\"}";
        }
        started_ = now;
        ready_at_ = now + 1200;
        const bool lose = oracle_.requests % 7 == 0;
        oracle_.lost_replies += lose;
        pending_ = lose ? UploadResponse{} : UploadResponse{
            200, "{\"receipts\":[" + receipts + "],\"server_time\":\""
                + format_occurred_at(1796518800000LL + static_cast<std::int64_t>(absolute_now)) + "\"}"};
        return true;
    }
    std::optional<UploadResponse> poll_post() override
    {
        if (!pending_ || now < ready_at_) return std::nullopt;
        auto reply = std::move(*pending_);
        pending_.reset();
        reply.started_uptime_ms = started_;
        reply.finished_uptime_ms = ready_at_;
        return reply;
    }
    bool store_delivery(const UploadDelivery &delivery) override
    {
        ++oracle_.delivery_calls;
        if (oracle_.delivery_calls == 11) {
            ++oracle_.checkpoint_failures;
            return false;
        }
        return progress_.save(delivery.next_cursor);
    }
    bool pending() const { return pending_.has_value(); }
    std::uint64_t now = 0;
    std::uint64_t absolute_now = 0;
private:
    MemberRoster &roster_;
    Progress &progress_;
    Oracle &oracle_;
    std::optional<UploadResponse> pending_;
    std::uint64_t ready_at_ = 0;
    std::uint64_t started_ = 0;
};

class Device {
public:
    Device(const std::filesystem::path &root, Oracle &oracle, std::uint32_t boot)
        : storage(root / "events.bin", sectors, false), progress(root), queue(storage, boot, 30000, &progress),
          roster_storage(root / "roster.bin"), roster(roster_storage), faces(roster, (root / "face-").string()),
          anchors(root), clock(anchors, boot), feedback(oracle), server(roster, progress, oracle),
          terminal(queue, roster, roster, faces, feedback, device_id, server, clock)
    {
        require(roster.open() && roster.entries().size() == 19, "restart reloads 17 members and both legacy demo records");
        std::size_t cursor = 0;
        require(progress.cursor(cursor), "restart reads durable upload cursor");
        Event event{};
        QueueStatus status;
        while ((status = queue.next(cursor, event)) == QueueStatus::ok) {
            const auto found = oracle.expected.find(event_id(event));
            require(found != oracle.expected.end() && found->second.member_key == event.member_key
                        && found->second.uptime_ms == event.uptime_ms, "pending disk events survive reboot unchanged");
        }
        require(status == QueueStatus::end, "recovered pending queue remains readable");
    }
    FileFlash storage;
    Progress progress;
    AttendanceQueue queue;
    DiskRoster roster_storage;
    MemberRoster roster;
    FaceFeatureFiles faces;
    FileClockAnchors anchors;
    AttendanceClock clock;
    Feedback feedback;
    Server server;
    AttendanceTerminal terminal;
    AutomaticCheckIn automatic;
};

void run(const std::filesystem::path &root)
{
    std::filesystem::create_directories(root);
    // Each invocation gets a fresh directory from CTest's temporary build tree.
    require(!std::filesystem::exists(root / "roster.bin"), "use a fresh soak directory");
    { FileFlash initialize(root / "events.bin", sectors); }
    {
        DiskRoster store(root / "roster.bin");
        MemberRoster roster(store);
        require(roster.open(), "initialize synthetic roster");
        require(roster.add_identity({30, 530, "DEMO-01", "Demo one"})
                    && roster.add_identity({31, 531, "DEMO-02", "Demo two"}), "preserve both legacy demo records");
        FaceFeatureFiles faces(roster, (root / "face-").string());
        for (std::uint32_t key = 1; key <= 17; ++key) {
            std::array<float, 17> feature{};
            feature[key - 1] = 1.0f;
            require(roster.add_identity({key, 500 + key, identity(key), "Synthetic " + std::to_string(key)})
                        && faces.enroll(key, feature.data(), feature.size()), "enroll all 17 simulated feature profiles");
            const auto match = faces.recognize(feature.data(), feature.size());
            require(match && match->face_id == 500 + key && roster.member_key(match->face_id) == key,
                    "17 synthetic vectors map to distinct fixed member identities");
        }
    }
    Oracle oracle;
    std::unique_ptr<Device> device;
    std::uint64_t origin = 0;
    auto reboot = [&](std::uint64_t absolute) {
        device.reset();
        origin = absolute;
        ++oracle.reboots;
        device = std::make_unique<Device>(root, oracle, static_cast<std::uint32_t>(100 + oracle.reboots));
    };
    auto tick = [&](std::uint64_t absolute, bool online, std::optional<FaceObservation> observation) {
        auto &current = *device;
        current.server.now = absolute - origin;
        current.server.absolute_now = absolute;
        require(current.automatic.capture_due(current.server.now), "scheduled soak sample");
        if (const auto match = current.automatic.observe(observation)) current.terminal.check_in(*match, current.server.now);
        const auto result = current.terminal.poll(online, 0);
        require(!result || result->status == UploadStatus::idle || result->status == UploadStatus::progressed
                    || result->status == UploadStatus::no_reply || result->status == UploadStatus::checkpoint_error,
                "only planned network and checkpoint faults occur");
    };
    std::uint64_t last = 0;
    for (unsigned date = 0; date < 14; ++date) {
        reboot(date * day);
        for (unsigned round = 0; round < 8; ++round) {
            const bool online = round >= 3 && round <= 5;
            const auto before = oracle.requests;
            last = date * day + (round + 1) * hour;
            for (unsigned repeat = 0; repeat < 2; ++repeat) {
                for (std::uint32_t key = 1; key <= 17; ++key) {
                    for (unsigned frame = 0; frame < 3; ++frame) {
                        tick(last, online, FaceObservation{RecognitionStatus::matched, 500 + key});
                        last += 400;
                    }
                }
            }
            if (!online) require(oracle.requests == before, "offline rounds do not start HTTP requests");
            if (date == 4 && round == 3) {
                // Start a final visit and reboot after the server commits but before the device receives its reply.
                last += 31000;
                tick(last, true, FaceObservation{RecognitionStatus::matched, 501});
                last += 400;
                tick(last, true, FaceObservation{RecognitionStatus::matched, 501});
                require(device->server.pending(), "reboot occurs with a committed request awaiting its reply");
                reboot(last + 1);
            }
        }
    }
    last += hour;
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        tick(last, true, FaceObservation{RecognitionStatus::no_face, 0});
        last += 2000;
    }
    require(oracle.expected.size() == 14 * 8 * 17 + 1 && oracle.repeated == 14 * 8 * 17,
            "one recorded visit per member per round and every cooldown retry is rejected");
    require(oracle.received.size() == oracle.expected.size(), "all committed events reached the server exactly once");
    for (const auto &[id, event] : oracle.expected) {
        require(oracle.received.at(id) == identity(event.member_key), "final server identity matches the original event");
    }
    for (std::size_t i = 0; i < oracle.per_member.size(); ++i) {
        require(oracle.per_member[i] == 14 * 8 + (i == 0 ? 1 : 0), "all 17 people retain their expected individual totals");
    }
    std::size_t cursor = 0;
    Event event{};
    QueueReclaimState reclaimed;
    require(device->progress.cursor(cursor) && device->queue.next(cursor, event) == QueueStatus::end,
            "final persisted checkpoint covers every queued event");
    require(device->progress.read(reclaimed) && reclaimed.first_slot > sectors * 85 * 2,
            "confirmed-sector reclaim crosses the physical ring at least twice");
    require(oracle.lost_replies > 0 && oracle.duplicate_receipts > 0 && oracle.checkpoint_failures == 1
                && oracle.reboots == 15, "combined loss, retry, checkpoint fault and 15 device boots all ran");
    std::ofstream report(root / "summary.json");
    report << "{\n  \"members\":17,\n  \"virtual_days\":14,\n  \"recorded\":" << oracle.expected.size()
           << ",\n  \"cooldown_rejections\":" << oracle.repeated << ",\n  \"unique_server_events\":" << oracle.received.size()
           << ",\n  \"lost_replies\":" << oracle.lost_replies << ",\n  \"duplicate_receipts\":" << oracle.duplicate_receipts
           << ",\n  \"checkpoint_failures\":" << oracle.checkpoint_failures << ",\n  \"boots\":" << oracle.reboots
           << ",\n  \"reclaimed_slots\":" << reclaimed.first_slot << ",\n  \"flash_bytes\":" << sectors * 4096
           << ",\n  \"result\":\"passed\"\n}\n";
    report.close();
    require(report.good(), "write reproducible soak evidence");
    std::cout << "PASS 17 members, 14 virtual days, " << oracle.expected.size() << " durable events, "
              << oracle.repeated << " cooldown rejections, " << oracle.reboots << " boots, "
              << oracle.lost_replies << " lost replies, " << oracle.duplicate_receipts << " duplicate receipts\n";
    std::cout << "PASS two physical ring wraps, original IDs and member totals, no lost or duplicate stored events\n";
}
} // namespace

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "expected a simulation directory");
        // Preserve earlier evidence and allow repeated CTest runs against the same build.
        const auto root = std::filesystem::path(argv[1]);
        std::filesystem::create_directories(root);
        unsigned run_id = 1;
        while (std::filesystem::exists(root / std::to_string(run_id))) ++run_id;
        run(root / std::to_string(run_id));
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
