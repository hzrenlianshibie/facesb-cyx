#include "committed_feedback.hpp"

namespace attendance {

void CommittedFeedback::notify(const CheckInNotice &notice)
{
    status_.notify(notice);
    if (notice.status != CheckInStatus::recorded || !notice.event || notice.event->member_key != notice.member_key) {
        return;
    }
    outputs_.pulse_green();
    if (const auto *member = roster_.find(notice.member_key)) {
        outputs_.say(member->spoken_name + "打卡成功");
    }
}

} // namespace attendance
