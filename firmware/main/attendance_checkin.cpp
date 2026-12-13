#include "attendance_checkin.hpp"

namespace attendance {
namespace {

CheckInStatus checkin_status(QueueStatus status)
{
    switch (status) {
    case QueueStatus::ok: return CheckInStatus::recorded;
    case QueueStatus::repeated: return CheckInStatus::repeated;
    case QueueStatus::full: return CheckInStatus::full;
    case QueueStatus::invalid: return CheckInStatus::invalid_input;
    case QueueStatus::io_error:
    case QueueStatus::corrupt:
    case QueueStatus::end: return CheckInStatus::storage_error;
    }
    return CheckInStatus::storage_error;
}

std::optional<CheckInStatus> member_rejection(MemberStates &members, std::uint32_t member_key)
{
    if (member_key == 0) {
        return CheckInStatus::invalid_input;
    }
    switch (members.member_state(member_key)) {
    case MemberState::active: return std::nullopt;
    case MemberState::unknown: return CheckInStatus::unrecognized;
    case MemberState::removal_pending:
    case MemberState::removed: return CheckInStatus::member_disabled;
    case MemberState::storage_error: return CheckInStatus::storage_error;
    }
    return CheckInStatus::storage_error;
}

} // namespace

CheckInStatus process_recognition(AttendanceQueue &queue, MemberStates &members, const RecognitionResult &recognition,
                                  std::uint64_t uptime_ms, CheckInFeedback &feedback)
{
    switch (recognition.status) {
    case RecognitionStatus::no_face:
    case RecognitionStatus::multiple_faces:
        return CheckInStatus::ignored;
    case RecognitionStatus::unrecognized:
        feedback.notify({CheckInStatus::unrecognized, 0, std::nullopt});
        return CheckInStatus::unrecognized;
    case RecognitionStatus::matched:
        break;
    default:
        feedback.notify({CheckInStatus::invalid_input, 0, std::nullopt});
        return CheckInStatus::invalid_input;
    }

    if (const auto rejected = member_rejection(members, recognition.member_key)) {
        feedback.notify({*rejected, recognition.member_key, std::nullopt});
        return *rejected;
    }
    Event event{};
    const auto status = checkin_status(queue.append(recognition.member_key, uptime_ms, event));
    const auto committed = status == CheckInStatus::recorded ? std::optional<Event>{event} : std::nullopt;
    feedback.notify({status, recognition.member_key, committed});
    return status;
}

CheckInStatus process_face_observation(AttendanceQueue &queue, MemberStates &members, const FaceMemberLookup &lookup,
                                       const FaceObservation &observation, std::uint64_t uptime_ms,
                                       CheckInFeedback &feedback)
{
    RecognitionResult recognition{observation.status};
    if (observation.status == RecognitionStatus::matched) {
        recognition.member_key = lookup.member_key(observation.face_id).value_or(0);
    }
    return process_recognition(queue, members, recognition, uptime_ms, feedback);
}

} // namespace attendance
