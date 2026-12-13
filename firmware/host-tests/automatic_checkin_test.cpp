#include "automatic_checkin.hpp"
#include "file_checkin_feedback.hpp"

#include <iostream>
#include <vector>

namespace {
using namespace attendance;
using namespace attendance_test;

constexpr FaceObservation first{RecognitionStatus::matched, 501};
constexpr FaceObservation second{RecognitionStatus::matched, 502};
constexpr FaceObservation empty{RecognitionStatus::no_face};
constexpr FaceObservation crowd{RecognitionStatus::multiple_faces};
constexpr FaceObservation unknown{RecognitionStatus::unrecognized};

class DemoRoster final : public FaceMemberLookup, public MemberStates {
public:
    std::optional<std::uint32_t> member_key(std::uint32_t face_id) const override
    {
        switch (face_id) {
        case 501: return 7;
        case 502: return 8;
        default: return std::nullopt;
        }
    }

    MemberState member_state(std::uint32_t key) override
    {
        return key == 7 || key == 8 ? MemberState::active : MemberState::unknown;
    }
};

class SimulatedCamera {
public:
    explicit SimulatedCamera(const std::filesystem::path &image) : storage(image, 1), queue(storage, 78), feedback(image) {}

    std::optional<CheckInStatus> sample(std::uint64_t time, std::optional<FaceObservation> input)
    {
        require(automatic.capture_due(time), "the frame is scheduled for capture");
        const auto check_in = automatic.observe(input);
        if (!check_in) {
            return std::nullopt;
        }
        return process_face_observation(queue, roster, roster, *check_in, time, feedback);
    }

    std::vector<Event> records()
    {
        std::vector<Event> events;
        std::size_t cursor = 0;
        Event event{};
        QueueStatus status;
        while ((status = queue.next(cursor, event)) == QueueStatus::ok) {
            events.push_back(event);
        }
        require(status == QueueStatus::end, "read the entire committed queue");
        return events;
    }

    AutomaticCheckIn automatic;
    FileFlash storage;
    AttendanceQueue queue;
    RecordingCheckInFeedback feedback;
    DemoRoster roster;
};

void check_one_visit(const std::filesystem::path &image)
{
    SimulatedCamera camera(image);
    require(!camera.sample(0, first) && !camera.automatic.capture_due(399), "one frame and a short interval never qualify");
    require(camera.sample(400, first) == CheckInStatus::recorded, "two scheduled matches record the same member");
    require(!camera.sample(800, empty) && !camera.sample(1200, first), "one empty frame does not end a visit");
    require(!camera.sample(1600, second) && !camera.sample(2000, first), "an isolated different match does not switch members");
    require(!camera.sample(2400, crowd) && !camera.sample(2800, unknown), "ambiguous people do not create events");
    for (std::uint64_t time = 3200; time <= 36000; time += 400) {
        require(!camera.sample(time, first), "a continuous visit stays latched after the 30-second window");
    }
    require(camera.feedback.notices.size() == 1, "holding the same face does not repeat feedback");
    require(!camera.sample(36400, empty) && !camera.sample(36800, empty), "two clear frames release the visit");
    require(!camera.sample(37200, first) && camera.sample(37600, first) == CheckInStatus::recorded,
            "the member can return for a new check-in after leaving and passing 30 seconds");
    const auto recorded = camera.records();
    require(recorded.size() == 2 && recorded[0].member_key == 7 && recorded[0].uptime_ms == 400
                && recorded[1].member_key == 7 && recorded[1].uptime_ms == 37600,
            "only the two distinct visits enter the durable queue");
    std::cout << "PASS periodic capture, intermittent frames, long continuous visit, and confirmed departure\n";
}

void check_switch_and_interval(const std::filesystem::path &image)
{
    SimulatedCamera camera(image);
    camera.sample(0, first);
    require(camera.sample(400, first) == CheckInStatus::recorded, "first person check-in");
    require(!camera.sample(800, second) && camera.sample(1200, second) == CheckInStatus::recorded,
            "a different person can check in immediately without an empty frame");
    require(!camera.sample(1600, first) && camera.sample(2000, first) == CheckInStatus::repeated,
            "alternation does not bypass the first member's 30-second limit");
    for (std::uint64_t time = 2400; time <= 30400; time += 400) {
        require(!camera.sample(time, first), "a suppressed visit does not become a delayed success while standing still");
    }
    require(!camera.sample(30800, second) && camera.sample(31200, second) == CheckInStatus::recorded,
            "new visit by the second person qualifies at that member's exact 30-second boundary");
    const auto recorded = camera.records();
    require(recorded.size() == 3 && recorded[0].member_key == 7 && recorded[1].member_key == 8
                && recorded[2].member_key == 8 && recorded[2].uptime_ms == 31200,
            "firmware keeps stable identities when the camera switches between two people");
    std::cout << "PASS direct person switch, per-member cooldown, exact boundary, and suppressed continuous return\n";
}

void check_gap_and_pause(const std::filesystem::path &image)
{
    SimulatedCamera camera(image);
    require(!camera.sample(0, first) && !camera.sample(10000, first), "distant samples cannot confirm a match across a stall");
    require(camera.sample(10400, first) == CheckInStatus::recorded, "confirm with a fresh adjacent sample");
    camera.automatic.set_enabled(false);
    require(!camera.automatic.capture_due(12000) && !camera.automatic.observe(second), "pause never schedules or admits a frame");
    camera.automatic.set_enabled(true);
    require(!camera.sample(50000, first) && !camera.sample(50400, first), "resuming does not rearm a held face");
    require(!camera.sample(50800, empty) && !camera.sample(51200, std::nullopt)
                && !camera.sample(51600, empty) && !camera.sample(52000, first) && !camera.sample(52400, first),
            "a failed frame cannot build a departure streak");
    require(!camera.sample(52800, empty) && !camera.sample(58000, empty)
                && !camera.sample(58400, first) && !camera.sample(58800, first),
            "an upload-sized gap cannot turn old clear frames into a departure");
    require(!camera.sample(59200, second) && camera.sample(59600, second) == CheckInStatus::recorded,
            "a fresh two-frame switch qualifies after interruption");
    require(camera.records().size() == 2, "gaps and pauses create no extra queued check-ins");
    std::cout << "PASS pause and resume, failed frames, and long stalls preserve the active visit\n";
}

void check_failed_write(const std::filesystem::path &image)
{
    SimulatedCamera camera(image);
    camera.storage.interrupt_program(0, 8);
    camera.sample(0, first);
    require(camera.sample(400, first) == CheckInStatus::storage_error && camera.records().empty(),
            "no successful event on a failed write");
    require(!camera.sample(800, first) && !camera.sample(40000, first), "a failed attempt does not retry against a held face");
    camera.sample(40400, empty);
    camera.sample(40800, empty);
    camera.sample(41200, first);
    require(camera.sample(41600, first) == CheckInStatus::recorded && camera.records().size() == 1,
            "the member can retry with a fresh visit");
    std::cout << "PASS write failure emits no success and a fresh visit can safely retry\n";
}

void check_fast_interval_and_high_confidence(const std::filesystem::path &image)
{
    std::filesystem::remove(image);
    SimulatedCamera camera(image);
    camera.automatic = AutomaticCheckIn(AutomaticCheckIn::fast_sample_interval_ms);

    const FaceObservation strong_first{RecognitionStatus::matched, 501, 0.72f};
    const FaceObservation borderline_second{RecognitionStatus::matched, 502, 0.45f};

    require(camera.sample(0, strong_first) == CheckInStatus::recorded,
            "high-confidence match triggers on the first frame");
    require(!camera.automatic.capture_due(199), "fast interval still throttles under 200ms");
    require(!camera.sample(200, borderline_second), "borderline match requires 2 frames");
    require(camera.sample(400, borderline_second) == CheckInStatus::recorded,
            "borderline match confirms on 2nd frame at 200ms cadence");
    std::cout << "PASS 200ms fast cadence and single-frame high-confidence trigger\n";
}
} // namespace

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "supply a directory for simulated camera events");
        const std::filesystem::path directory(argv[1]);
        std::filesystem::create_directories(directory);
        check_one_visit(directory / "held.bin");
        check_switch_and_interval(directory / "switch.bin");
        check_gap_and_pause(directory / "interruption.bin");
        check_failed_write(directory / "write-error.bin");
        check_fast_interval_and_high_confidence(directory / "fast.bin");
    } catch (const std::exception &error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
