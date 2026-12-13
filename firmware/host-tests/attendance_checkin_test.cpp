#include "file_checkin_feedback.hpp"
#include "file_member_removals.hpp"

#include <iostream>

namespace {

using namespace attendance;
using attendance_test::FileFlash;
using attendance_test::RecordingCheckInFeedback;
using attendance_test::require;

class ActiveMembers final : public MemberStates {
public:
    MemberState member_state(std::uint32_t) override { return MemberState::active; }
};

class TestFaceLookup final : public FaceMemberLookup {
public:
    std::optional<std::uint32_t> member_key(std::uint32_t face_id) const override
    {
        ++lookups;
        switch (face_id) {
        case 701: return 1;
        case 702: return 2;
        case 703: return 87; // A stale mapping to a member absent from the roster.
        default: return std::nullopt;
        }
    }

    mutable unsigned lookups = 0;
};

void check_face_mapping(const std::filesystem::path &directory)
{
    const auto image = directory / "mapped-faces.bin";
    const auto roster = directory / "mapped-face-members";
    std::filesystem::remove(roster / "member-1");
    FileFlash storage(image, 1);
    AttendanceQueue queue(storage, 54);
    RecordingCheckInFeedback feedback(image);
    attendance_test::FileMemberRemovals members(roster);
    TestFaceLookup lookup;
    require(process_face_observation(queue, members, lookup, {RecognitionStatus::multiple_faces, 701}, 10, feedback)
                == CheckInStatus::ignored && lookup.lookups == 0, "only look up one matched face");
    require(process_face_observation(queue, members, lookup, {RecognitionStatus::matched, 1}, 20, feedback)
                == CheckInStatus::invalid_input, "never treat a raw face ID as a member key");
    require(process_face_observation(queue, members, lookup, {RecognitionStatus::matched, 703}, 30, feedback)
                == CheckInStatus::unrecognized, "reject a mapping to an absent member");
    require(members.save_removal_state(1, MemberState::removal_pending), "seed a disabled member with a face mapping");
    require(process_face_observation(queue, members, lookup, {RecognitionStatus::matched, 701}, 40, feedback)
                == CheckInStatus::member_disabled, "a mapped but disabled member cannot check in");
    storage.interrupt_program(0, 8);
    const FaceObservation valid{RecognitionStatus::matched, 702};
    require(process_face_observation(queue, members, lookup, valid, 50, feedback) == CheckInStatus::storage_error,
            "a mapped face does not report success when storage fails");
    require(process_face_observation(queue, members, lookup, valid, 60, feedback) == CheckInStatus::recorded
                && feedback.notices.back().event->member_key == 2 && feedback.notices.back().event->sequence == 0,
            "the successful event stores the stable member key, not the face ID");
    std::cout << "PASS raw face mapping, stale mapping, disabled member, and storage-before-success at the device entry\n";
}

void check_recognition_and_repeats(const std::filesystem::path &image)
{
    FileFlash flash(image, 1);
    AttendanceQueue queue(flash, 51);
    RecordingCheckInFeedback feedback(image);
    ActiveMembers members;
    require(process_recognition(queue, members, {RecognitionStatus::no_face}, 100, feedback) == CheckInStatus::ignored
                && process_recognition(queue, members, {RecognitionStatus::multiple_faces}, 110, feedback) == CheckInStatus::ignored
                && feedback.notices.empty(), "ambiguous or absent faces produce no check-in feedback");
    require(process_recognition(queue, members, {RecognitionStatus::unrecognized}, 200, feedback) == CheckInStatus::unrecognized
                && feedback.notices.back().status == CheckInStatus::unrecognized,
            "an unrecognized face produces its own feedback");
    require(process_recognition(queue, members, {RecognitionStatus::matched, 0}, 300, feedback) == CheckInStatus::invalid_input
                && feedback.notices.back().status == CheckInStatus::invalid_input, "invalid roster key is not recorded");
    require(process_recognition(queue, members, {RecognitionStatus::matched, 1}, 1000, feedback) == CheckInStatus::recorded
                && feedback.notices.back().event->sequence == 0, "confirmed storage triggers the first success");
    require(process_recognition(queue, members, {RecognitionStatus::matched, 2}, 2000, feedback) == CheckInStatus::recorded,
            "a different person can check in right away");
    require(process_recognition(queue, members, {RecognitionStatus::matched, 1}, 30999, feedback) == CheckInStatus::repeated
                && feedback.notices.back().status == CheckInStatus::repeated, "same person gets repeated feedback before 30 s");
    require(process_recognition(queue, members, {RecognitionStatus::matched, 1}, 31000, feedback) == CheckInStatus::recorded
                && feedback.notices.back().event->sequence == 2, "exactly 30 s admits a fresh check-in");
    require(feedback.notices.size() == 6, "each processed result produces at most one notice");
}

void check_failed_write(const std::filesystem::path &image, int program, std::size_t bytes)
{
    FileFlash flash(image, 1);
    AttendanceQueue queue(flash, 52);
    RecordingCheckInFeedback feedback(image);
    ActiveMembers members;
    flash.interrupt_program(program, bytes);
    require(process_recognition(queue, members, {RecognitionStatus::matched, 1}, 500, feedback) == CheckInStatus::storage_error
                && feedback.notices.size() == 1 && feedback.notices.back().status == CheckInStatus::storage_error,
            "an interrupted write only produces storage-error feedback");
    std::size_t cursor = 0;
    Event event;
    require(queue.next(cursor, event) == QueueStatus::end, "interrupted record is never a pending event");
    require(process_recognition(queue, members, {RecognitionStatus::matched, 1}, 600, feedback) == CheckInStatus::recorded
                && feedback.notices.back().event->sequence == 0, "failed write does not start the repeat window");
}

void check_full_queue(const std::filesystem::path &image)
{
    FileFlash flash(image, 1);
    AttendanceQueue queue(flash, 53);
    RecordingCheckInFeedback feedback(image);
    ActiveMembers members;
    Event event;
    constexpr std::uint32_t slots = 85;
    for (std::uint32_t index = 0; index < slots; ++index) {
        require(queue.append(index + 1, index, event) == QueueStatus::ok, "fill the simulated sector");
    }
    require(process_recognition(queue, members, {RecognitionStatus::matched, 100}, 60000, feedback) == CheckInStatus::full
                && feedback.notices.size() == 1 && feedback.notices.back().status == CheckInStatus::full,
            "a full queue emits full feedback and no success");
    std::size_t cursor = 0;
    for (std::uint32_t index = 0; index < slots; ++index) {
        require(queue.next(cursor, event) == QueueStatus::ok && event.sequence == index
                    && event.member_key == index + 1, "the earlier entries stay intact after reporting full");
    }
    require(queue.next(cursor, event) == QueueStatus::end, "no extra event enters the full queue");
}

} // namespace

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "supply a directory for simulated flash");
        const std::filesystem::path directory(argv[1]);
        std::filesystem::create_directories(directory);
        check_face_mapping(directory);
        check_recognition_and_repeats(directory / "recognition.bin");
        check_failed_write(directory / "payload-error.bin", 0, 8);
        check_failed_write(directory / "marker-error.bin", 1, 2);
        check_full_queue(directory / "full.bin");
        std::cout << "PASS recognized faces, storage-before-success, 30-second repeats, interrupted writes, and full queue\n";
    } catch (const std::exception &error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
