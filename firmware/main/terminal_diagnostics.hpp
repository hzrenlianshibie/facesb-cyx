#pragma once

#include "attendance_terminal.hpp"

namespace attendance {

enum class OutputState { starting, unavailable, ready, queued, active, sent, failed, queue_full };
const char *output_state_name(OutputState state);
const char *checkin_status_name(CheckInStatus status);
const char *upload_status_name(UploadStatus status);
const char *queue_status_name(QueueStatus status);

struct CheckInDiagnostic {
    CheckInStatus status;
    std::uint32_t member_key;
    std::uint64_t uptime_ms;
};
struct UploadDiagnostic {
    UploadStatus status;
    bool clock_anchor_failed;
    std::uint64_t uptime_ms;
};

// Main-loop observations for this boot. Idle polls preserve the last actual upload result.
struct TerminalDiagnostics {
    std::optional<CheckInDiagnostic> check_in;
    std::optional<UploadDiagnostic> upload;
    void note_check_in(const CheckInNotice &notice, std::uint64_t now_ms)
    {
        check_in = CheckInDiagnostic{notice.status, notice.member_key, now_ms};
    }
    void note_upload(const TerminalUploadResult &result, std::uint64_t now_ms)
    {
        if (result.status != UploadStatus::idle || result.clock_anchor_failed) {
            upload = UploadDiagnostic{result.status, result.clock_anchor_failed, now_ms};
        }
    }
};
} // namespace attendance
