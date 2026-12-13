#pragma once

#include "attendance_checkin.hpp"

namespace attendance {

class AutomaticCheckIn {
public:
    static constexpr std::uint64_t sample_interval_ms = 400;
    static constexpr std::uint64_t fast_sample_interval_ms = 200;
    static constexpr std::uint64_t max_confirmation_gap_ms = 1500;
    static constexpr float fast_confirm_score = 0.56f;

    explicit AutomaticCheckIn(std::uint64_t interval_ms = sample_interval_ms)
        : interval_ms_(interval_ms) {}

    bool enabled() const { return enabled_; }
    void set_enabled(bool enabled);
    void reset_confirmation();

    // Call before starting an observation. Skipped intervals never accumulate in a backlog.
    bool capture_due(std::uint64_t now_ms);
    // An empty observation is a frame or recognition error. It cannot establish a departure.
    std::optional<FaceObservation> observe(std::optional<FaceObservation> observation);

private:
    std::uint64_t interval_ms_ = sample_interval_ms;
    bool enabled_ = true;
    std::optional<std::uint64_t> last_capture_ms_;
    std::optional<FaceObservation> candidate_;
    std::uint32_t held_face_id_ = 0;
};

} // namespace attendance
