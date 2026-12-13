#include "automatic_checkin.hpp"

namespace attendance {

void AutomaticCheckIn::set_enabled(bool enabled)
{
    if (enabled_ != enabled) {
        enabled_ = enabled;
        reset_confirmation();
        last_capture_ms_.reset();
    }
}

void AutomaticCheckIn::reset_confirmation()
{
    candidate_.reset();
}

bool AutomaticCheckIn::capture_due(std::uint64_t now_ms)
{
    if (!enabled_) {
        return false;
    }
    if (last_capture_ms_) {
        const auto elapsed = now_ms - *last_capture_ms_;
        if (elapsed < interval_ms_) {
            return false;
        }
        if (elapsed > max_confirmation_gap_ms) {
            reset_confirmation();
        }
    }
    last_capture_ms_ = now_ms;
    return true;
}

std::optional<FaceObservation> AutomaticCheckIn::observe(std::optional<FaceObservation> observation)
{
    if (!enabled_) {
        return std::nullopt;
    }
    const bool matched = observation && observation->status == RecognitionStatus::matched && observation->face_id != 0;
    const bool clear = observation && observation->status == RecognitionStatus::no_face;
    if (!matched && !clear) {
        reset_confirmation();
        return std::nullopt;
    }
    const bool fast_matched = matched && observation->score >= fast_confirm_score;
    const bool confirmed = fast_matched || (candidate_ && candidate_->status == observation->status
        && (clear || candidate_->face_id == observation->face_id));
    candidate_ = observation;
    if (!confirmed) {
        return std::nullopt;
    }
    if (clear) {
        held_face_id_ = 0;
        return std::nullopt;
    }
    if (observation->face_id == held_face_id_) {
        return std::nullopt;
    }
    // Only one attempt per visit. The persistent queue still enforces its per-member interval across visits.
    held_face_id_ = observation->face_id;
    return observation;
}

} // namespace attendance
