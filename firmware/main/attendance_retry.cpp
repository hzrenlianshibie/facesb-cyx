#include "attendance_retry.hpp"

#include <algorithm>

namespace attendance {

bool UploadRetry::ready(bool connected, std::uint64_t uptime_ms)
{
    const bool reconnected = connected && !was_connected_;
    was_connected_ = connected;
    return connected && (reconnected || delay_ms_ == 0
           || (uptime_ms >= failed_at_ms_ && uptime_ms - failed_at_ms_ >= delay_ms_));
}

void UploadRetry::failed(std::uint64_t uptime_ms, std::uint32_t jitter_seed)
{
    failed_at_ms_ = uptime_ms;
    const auto jitter_ms = jitter_seed % (next_base_ms_ / 4 + 1);
    delay_ms_ = std::min(max_delay_ms, next_base_ms_ + jitter_ms);
    next_base_ms_ = std::min(max_delay_ms, next_base_ms_ * 2);
}

void UploadRetry::succeeded()
{
    delay_ms_ = 0;
    next_base_ms_ = first_delay_ms;
}

} // namespace attendance
