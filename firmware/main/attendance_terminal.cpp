#include "attendance_terminal.hpp"

#include <utility>

namespace attendance {

AttendanceTerminal::AttendanceTerminal(AttendanceQueue &queue, MemberRemovalStore &members,
                                       const FaceMemberLookup &lookup, MemberFaceStore &faces, CheckInFeedback &feedback,
                                       std::string device_id, UploadProgressServices &services, AttendanceClock &clock)
    : queue_(queue), members_(members), lookup_(lookup), faces_(faces), feedback_(feedback), upload_(services, clock),
      runner_(queue, std::move(device_id), upload_, &clock)
{
}

CheckInStatus AttendanceTerminal::check_in(const FaceObservation &observation, std::uint64_t uptime_ms)
{
    return process_face_observation(queue_, members_, lookup_, observation, uptime_ms, feedback_);
}

MemberRemoval AttendanceTerminal::remove(std::uint32_t member_key)
{
    return remove_member(member_key, members_, faces_);
}

std::optional<TerminalUploadResult> AttendanceTerminal::poll(bool online, std::uint32_t jitter_seed)
{
    upload_.anchor_failed = false;
    const auto result = runner_.poll(online, jitter_seed);
    if (!result) {
        return std::nullopt;
    }
    return TerminalUploadResult{*result, upload_.anchor_failed};
}

bool AttendanceTerminal::ClockedUpload::begin_post(std::string_view path, std::string_view body)
{
    request_started_ms_ = uptime_ms();
    return services_.begin_post(path, body);
}

std::optional<UploadResponse> AttendanceTerminal::ClockedUpload::poll_post()
{
    auto response = services_.poll_post();
    if (!response) {
        return std::nullopt;
    }
    const auto finished_ms = uptime_ms();
    if (response->finished_uptime_ms >= response->started_uptime_ms && response->finished_uptime_ms != 0) {
        sample_uptime_ms_ = response->started_uptime_ms
            + (response->finished_uptime_ms - response->started_uptime_ms) / 2;
    } else {
        sample_uptime_ms_ = request_started_ms_ + (finished_ms - request_started_ms_) / 2;
    }
    return response;
}

UploadResponse AttendanceTerminal::ClockedUpload::post_events(std::string_view path, std::string_view body)
{
    const auto request_started_ms = uptime_ms();
    auto response = services_.post_events(path, body);
    sample_uptime_ms_ = request_started_ms + (uptime_ms() - request_started_ms) / 2;
    return response;
}

bool AttendanceTerminal::ClockedUpload::store_delivery(const UploadDelivery &delivery)
{
    if (!services_.store_delivery(delivery)) {
        return false;
    }
    anchor_failed = !clock_.synchronize(sample_uptime_ms_, delivery.server_time_ms);
    return true;
}

} // namespace attendance
