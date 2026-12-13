#pragma once

#include "attendance_checkin.hpp"
#include "file_flash.hpp"

#include <vector>

namespace attendance_test {

class RecordingCheckInFeedback final : public attendance::CheckInFeedback {
public:
    explicit RecordingCheckInFeedback(const std::filesystem::path &image, std::size_t sectors = 1)
        : image_(image), sectors_(sectors) {}

    void notify(const attendance::CheckInNotice &notice) override
    {
        using attendance::CheckInStatus;
        using attendance::Event;
        using attendance::QueueStatus;
        if (notice.status == CheckInStatus::recorded) {
            require(notice.event && notice.member_key == notice.event->member_key,
                    "success feedback must include the committed event");
            FileFlash persisted(image_, sectors_, false);
            AttendanceQueue reopened(persisted, notice.event->boot_id);
            std::size_t cursor = 0;
            Event stored;
            bool found = false;
            while (reopened.next(cursor, stored) == QueueStatus::ok) {
                if (stored.boot_id == notice.event->boot_id && stored.sequence == notice.event->sequence) {
                    found = stored.member_key == notice.member_key && stored.uptime_ms == notice.event->uptime_ms;
                    break;
                }
            }
            require(found, "success feedback must run after the event is readable from storage");
        } else {
            require(!notice.event, "non-success feedback must not report a new event");
        }
        notices.push_back(notice);
    }

    std::vector<attendance::CheckInNotice> notices;

private:
    std::filesystem::path image_;
    std::size_t sectors_;
};

} // namespace attendance_test
