#pragma once

#include "attendance_queue.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace attendance {

enum class TimeState { untrusted, synced, backfilled };

struct EventTime {
    TimeState state = TimeState::untrusted;
    std::int64_t utc_ms = 0;
};

struct ClockAnchor {
    std::uint64_t uptime_ms;
    std::int64_t utc_ms;
};

class ClockAnchorStore {
public:
    virtual ~ClockAnchorStore() = default;
    // An empty result means this boot never saved a clock anchor. False means storage failed.
    virtual bool read(std::uint32_t boot_id, std::optional<ClockAnchor> &anchor) = 0;
    virtual bool save(std::uint32_t boot_id, const ClockAnchor &anchor) = 0;
};

class AttendanceClock {
public:
    AttendanceClock(ClockAnchorStore &store, std::uint32_t boot_id);

    // The two values describe the same instant. Keep the first stored anchor for this boot.
    bool synchronize(std::uint64_t uptime_ms, std::int64_t utc_ms);
    bool event_time(const Event &event, EventTime &time) const;

private:
    ClockAnchorStore &store_;
    const std::uint32_t boot_id_;
};

std::optional<std::int64_t> parse_server_time(std::string_view timestamp);
std::string format_occurred_at(std::int64_t utc_ms);

} // namespace attendance
