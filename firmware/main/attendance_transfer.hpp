#pragma once

#include "attendance_retry.hpp"
#include "attendance_upload.hpp"

namespace attendance {

class UploadProgressServices : public UploadServices {
public:
    // Read the same durable checkpoint written by store_delivery. A fresh queue starts at zero.
    virtual bool read_cursor(std::size_t &cursor) = 0;
    virtual std::uint64_t uptime_ms() const = 0;

    // Return before the server replies so the camera loop can keep sampling.
    virtual bool defer_post() const { return false; }
    virtual bool begin_post(std::string_view, std::string_view) { return false; }
    virtual std::optional<UploadResponse> poll_post() { return std::nullopt; }
};

class UploadRunner {
public:
    UploadRunner(AttendanceQueue &queue, std::string device_id, UploadProgressServices &services,
                 const AttendanceClock *clock = nullptr, std::size_t batch_limit = 16);

    // A disengaged result means the link is down, a deferred reply is still outstanding, or the retry delay has not expired.
    std::optional<UploadStatus> poll(bool connected, std::uint32_t jitter_seed);

private:
    std::optional<UploadStatus> finish(std::size_t cursor, UploadStatus status, std::uint32_t jitter_seed);
    AttendanceQueue &queue_;
    const std::string device_id_;
    UploadProgressServices &services_;
    const AttendanceClock *const clock_;
    const std::size_t batch_limit_;
    UploadRetry retry_;
    std::optional<PendingBatch> pending_;
};

} // namespace attendance
