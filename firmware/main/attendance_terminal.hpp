#pragma once

#include "attendance_checkin.hpp"
#include "attendance_transfer.hpp"

namespace attendance {

struct TerminalUploadResult {
    UploadStatus status;
    bool clock_anchor_failed;
};

// Run camera observations, management commands and uploads on the same device loop.
class AttendanceTerminal {
public:
    AttendanceTerminal(AttendanceQueue &queue, MemberRemovalStore &members, const FaceMemberLookup &lookup,
                       MemberFaceStore &faces, CheckInFeedback &feedback, std::string device_id,
                       UploadProgressServices &services, AttendanceClock &clock);
    AttendanceTerminal(const AttendanceTerminal &) = delete;
    AttendanceTerminal &operator=(const AttendanceTerminal &) = delete;

    CheckInStatus check_in(const FaceObservation &observation, std::uint64_t uptime_ms);
    MemberRemoval remove(std::uint32_t member_key);
    std::optional<TerminalUploadResult> poll(bool online, std::uint32_t jitter_seed);

private:
    class ClockedUpload final : public UploadProgressServices {
    public:
        ClockedUpload(UploadProgressServices &services, AttendanceClock &clock) : services_(services), clock_(clock) {}

        std::string member_id(std::uint32_t member_key) override { return services_.member_id(member_key); }
        bool read_cursor(std::size_t &cursor) override { return services_.read_cursor(cursor); }
        std::uint64_t uptime_ms() const override { return services_.uptime_ms(); }
        bool defer_post() const override { return services_.defer_post(); }
        bool begin_post(std::string_view path, std::string_view body) override;
        std::optional<UploadResponse> poll_post() override;
        UploadResponse post_events(std::string_view path, std::string_view body) override;
        bool store_delivery(const UploadDelivery &delivery) override;

        bool anchor_failed = false;

    private:
        UploadProgressServices &services_;
        AttendanceClock &clock_;
        std::uint64_t request_started_ms_ = 0;
        std::uint64_t sample_uptime_ms_ = 0;
    };

    AttendanceQueue &queue_;
    MemberRemovalStore &members_;
    const FaceMemberLookup &lookup_;
    MemberFaceStore &faces_;
    CheckInFeedback &feedback_;
    ClockedUpload upload_;
    UploadRunner runner_;
};

} // namespace attendance
