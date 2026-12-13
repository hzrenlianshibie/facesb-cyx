#include "file_checkin_feedback.hpp"
#include "file_member_removals.hpp"

#include <iostream>

namespace {

using namespace attendance;
using namespace attendance_test;

void check_removal(const std::filesystem::path &directory)
{
    constexpr std::uint32_t removed_key = 1;
    constexpr std::uint32_t retained_key = 2;
    const auto image = directory / "events.bin";
    const auto registry = directory / "members";
    std::filesystem::remove(registry / "member-1");
    const RecognitionResult known_face{RecognitionStatus::matched, removed_key};
    {
        FileFlash storage(image, 1);
        AttendanceQueue queue(storage, 61);
        FileMemberRemovals members(registry);
        SimulatedFaceRemoval faces(members);
        RecordingCheckInFeedback feedback(image);
        require(process_recognition(queue, members, known_face, 1000, feedback) == CheckInStatus::recorded,
                "store the last active member event offline");
        require(remove_member(0, members, faces) == MemberRemoval::unknown
                    && remove_member(87, members, faces) == MemberRemoval::unknown && faces.attempts == 0,
                "unknown removal cannot touch a face or another member");
        require(process_recognition(queue, members, {RecognitionStatus::matched, 87}, 1500, feedback)
                    == CheckInStatus::unrecognized, "unknown roster key never creates an event");
        members.fail_reads = true;
        require(remove_member(removed_key, members, faces) == MemberRemoval::disable_failed && faces.attempts == 0,
                "a membership read failure never deletes a face");
        require(process_recognition(queue, members, known_face, 32000, feedback) == CheckInStatus::storage_error,
                "an unreadable membership record never creates an event");
        members.fail_reads = false;
        members.failed_write = MemberState::removal_pending;
        require(remove_member(removed_key, members, faces) == MemberRemoval::disable_failed && faces.attempts == 0,
                "failed disable is never confirmed and never erases a face");
        members.failed_write.reset();
        faces.fail_erase = true;
        require(remove_member(removed_key, members, faces) == MemberRemoval::retry_required && faces.feature_present,
                "failed face erasure leaves a durable pending removal");
        require(process_recognition(queue, members, known_face, 33000, feedback) == CheckInStatus::member_disabled,
                "disabled status wins even outside the repeat interval");
    }

    FileFlash storage(image, 1, false);
    AttendanceQueue queue(storage, 62);
    FileMemberRemovals members(registry);
    SimulatedFaceRemoval faces(members);
    RecordingCheckInFeedback feedback(image);
    require(members.member_state(removed_key) == MemberState::removal_pending
                && process_recognition(queue, members, known_face, 500, feedback) == CheckInStatus::member_disabled,
            "a reboot preserves a pending disable even while the face can still match");
    members.failed_write = MemberState::removed;
    require(remove_member(removed_key, members, faces) == MemberRemoval::retry_required && !faces.feature_present,
            "uncommitted completion is not reported after erasure");
    FileMemberRemovals reopened(registry);
    require(reopened.member_state(removed_key) == MemberState::removal_pending,
            "pending state survives interruption between erasure and completion");
    require(remove_member(removed_key, reopened, faces) == MemberRemoval::removed && faces.attempts == 2,
            "resume after interruption when the face is already absent");
    require(remove_member(removed_key, reopened, faces) == MemberRemoval::removed && faces.attempts == 2,
            "a replay after completion needs no new erase");
    require(process_recognition(queue, reopened, known_face, 600, feedback) == CheckInStatus::member_disabled,
            "a completed removal does not admit a stale recognition");
    require(process_recognition(queue, reopened, {RecognitionStatus::matched, retained_key}, 700, feedback)
                == CheckInStatus::recorded, "another member remains active");
    std::size_t cursor = 0;
    Event event;
    require(queue.next(cursor, event) == QueueStatus::ok && event.member_key == removed_key
                && event.boot_id == 61 && event.sequence == 0,
            "the event from before deletion retains its original member key and event identity");
    require(queue.next(cursor, event) == QueueStatus::ok && event.member_key == retained_key
                && queue.next(cursor, event) == QueueStatus::end, "only the earlier event and the other member are pending");
}

} // namespace

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "supply a directory for simulated removal");
        const std::filesystem::path directory(argv[1]);
        std::filesystem::create_directories(directory);
        check_removal(directory);
        std::cout << "PASS durable disable, interrupted face removal, idempotent replay, and preserved offline event\n";
    } catch (const std::exception &error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
