#include "attendance_transfer.hpp"

#include <utility>

namespace attendance {

UploadRunner::UploadRunner(AttendanceQueue &queue, std::string device_id, UploadProgressServices &services,
                           const AttendanceClock *clock, std::size_t batch_limit)
    : queue_(queue), device_id_(std::move(device_id)), services_(services), clock_(clock), batch_limit_(batch_limit)
{
}

std::optional<UploadStatus> UploadRunner::finish(std::size_t cursor, UploadStatus status, std::uint32_t jitter_seed)
{
    if ((status == UploadStatus::progressed || status == UploadStatus::idle)
        && queue_.reclaim_confirmed(cursor, services_.uptime_ms()) != QueueStatus::ok) {
        status = UploadStatus::reclaim_error;
    }
    if (status == UploadStatus::progressed || status == UploadStatus::idle) {
        retry_.succeeded();
    } else {
        retry_.failed(services_.uptime_ms(), jitter_seed);
    }
    return status;
}

std::optional<UploadStatus> UploadRunner::poll(bool connected, std::uint32_t jitter_seed)
{
    if (pending_) {
        // Keep the link state current without abandoning the reply already on the wire.
        retry_.ready(connected, services_.uptime_ms());
        const auto response = services_.poll_post();
        if (!response) {
            return std::nullopt;
        }
        auto batch = std::move(*pending_);
        pending_.reset();
        std::size_t cursor = batch.next_cursor;
        const auto status = accept_post(batch, *response, services_, cursor);
        return finish(cursor, status, jitter_seed);
    }

    if (!retry_.ready(connected, services_.uptime_ms())) {
        return std::nullopt;
    }

    std::size_t cursor = 0;
    // A failed checkpoint operation may have committed before reporting failure.
    if (!services_.read_cursor(cursor)) {
        retry_.failed(services_.uptime_ms(), jitter_seed);
        return UploadStatus::checkpoint_error;
    }
    const auto prepared = prepare_post(queue_, cursor, device_id_, services_, batch_limit_, clock_);
    if (prepared.outcome != PreparePost::ready) {
        return finish(cursor, status_for(prepared.outcome), jitter_seed);
    }
    if (services_.defer_post()) {
        if (!services_.begin_post(upload_events_path, prepared.batch.body)) {
            retry_.failed(services_.uptime_ms(), jitter_seed);
            return UploadStatus::no_reply;
        }
        pending_ = prepared.batch;
        return std::nullopt;
    }
    const auto response = services_.post_events(upload_events_path, prepared.batch.body);
    const auto status = accept_post(prepared.batch, response, services_, cursor);
    return finish(cursor, status, jitter_seed);
}

} // namespace attendance
