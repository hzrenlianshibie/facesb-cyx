#include "terminal_diagnostics.hpp"

namespace attendance {
const char *output_state_name(OutputState state)
{
    switch (state) {
    case OutputState::starting: return "starting";
    case OutputState::unavailable: return "unavailable";
    case OutputState::ready: return "ready";
    case OutputState::queued: return "queued";
    case OutputState::active: return "active";
    case OutputState::sent: return "sent";
    case OutputState::failed: return "failed";
    case OutputState::queue_full: return "queue_full";
    }
    return "unknown";
}
const char *checkin_status_name(CheckInStatus status)
{
    switch (status) {
    case CheckInStatus::ignored: return "ignored";
    case CheckInStatus::unrecognized: return "unrecognized";
    case CheckInStatus::recorded: return "recorded";
    case CheckInStatus::repeated: return "repeated";
    case CheckInStatus::full: return "full";
    case CheckInStatus::invalid_input: return "invalid_input";
    case CheckInStatus::storage_error: return "storage_error";
    case CheckInStatus::member_disabled: return "member_disabled";
    }
    return "unknown";
}
const char *upload_status_name(UploadStatus status)
{
    switch (status) {
    case UploadStatus::progressed: return "progressed";
    case UploadStatus::idle: return "idle";
    case UploadStatus::invalid_input: return "invalid_input";
    case UploadStatus::queue_error: return "queue_error";
    case UploadStatus::clock_error: return "clock_error";
    case UploadStatus::encoding_error: return "encoding_error";
    case UploadStatus::no_reply: return "no_reply";
    case UploadStatus::http_error: return "http_error";
    case UploadStatus::invalid_reply: return "invalid_reply";
    case UploadStatus::checkpoint_error: return "checkpoint_error";
    case UploadStatus::reclaim_error: return "reclaim_error";
    }
    return "unknown";
}
const char *queue_status_name(QueueStatus status)
{
    switch (status) {
    case QueueStatus::ok: return "ok";
    case QueueStatus::repeated: return "repeated";
    case QueueStatus::full: return "full";
    case QueueStatus::invalid: return "invalid";
    case QueueStatus::io_error: return "io_error";
    case QueueStatus::corrupt: return "corrupt";
    case QueueStatus::end: return "end";
    }
    return "unknown";
}
} // namespace attendance
