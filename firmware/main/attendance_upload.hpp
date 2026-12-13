#pragma once

#include "attendance_clock.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace attendance {

enum class ReceiptStatus { accepted, duplicate, rejected };

struct UploadReceipt {
    std::string event_id;
    ReceiptStatus status;
    std::string reason;
};

struct DeviceCommand {
    std::int64_t command_id = 0;
    std::string device_id;
    std::string user_id;
    std::string type;
};

struct UploadDelivery {
    std::size_t next_cursor;
    std::int64_t server_time_ms;
    std::vector<UploadReceipt> receipts;
    std::vector<DeviceCommand> commands{};
    std::uint32_t heartbeat_interval_s = 60;
};

struct UploadResponse {
    int status_code = 0; // Zero means no HTTP reply was received.
    std::string body;
    // Bounds of the HTTP round trip, measured by the task that waits on the socket. Zero means unmeasured.
    std::uint64_t started_uptime_ms = 0;
    std::uint64_t finished_uptime_ms = 0;
};

class UploadServices {
public:
    virtual ~UploadServices() = default;
    virtual std::string member_id(std::uint32_t member_key) = 0;
    virtual UploadResponse post_events(std::string_view path, std::string_view body) = 0;
    // Persist the cursor and any rejection reasons together before reporting success.
    virtual bool store_delivery(const UploadDelivery &delivery) = 0;
};

enum class UploadStatus {
    progressed, idle, invalid_input, queue_error, clock_error, encoding_error,
    no_reply, http_error, invalid_reply, checkpoint_error, reclaim_error,
};

inline constexpr std::string_view upload_events_path = "/api/v1/device/events";

std::optional<std::vector<DeviceCommand>> parse_commands_json(
    std::string_view body, std::optional<std::int64_t> *out_server_time_ms = nullptr,
    int *out_voice_volume = nullptr, int *out_cooldown_seconds = nullptr);

struct PendingBatch {
    std::string body;
    std::vector<std::string> event_ids;
    std::size_t next_cursor = 0;
};

enum class PreparePost { ready, idle, invalid_input, queue_error, clock_error, encoding_error };

struct PreparedPost {
    PreparePost outcome = PreparePost::encoding_error;
    PendingBatch batch;
};

PreparedPost prepare_post(AttendanceQueue &queue, std::size_t cursor, const std::string &device_id,
                          UploadServices &services, std::size_t batch_limit = 16,
                          const AttendanceClock *clock = nullptr);
UploadStatus status_for(PreparePost outcome);
// Publish a reply for a batch prepared above. The cursor moves only after the delivery is stored.
UploadStatus accept_post(const PendingBatch &batch, const UploadResponse &response, UploadServices &services,
                         std::size_t &cursor);

// Sends one batch. On failure, reuse the same cursor to retry with the same event IDs.
UploadStatus upload_pending(AttendanceQueue &queue, std::size_t &cursor, const std::string &device_id,
                            UploadServices &services, std::size_t batch_limit = 16,
                            const AttendanceClock *clock = nullptr);

} // namespace attendance
