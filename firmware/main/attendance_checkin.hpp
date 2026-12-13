#pragma once

#include "attendance_members.hpp"
#include "attendance_queue.hpp"

namespace attendance {

enum class RecognitionStatus { no_face, multiple_faces, unrecognized, matched };

struct RecognitionResult {
    RecognitionStatus status;
    // A matched result carries a stable device-local roster key, independent of the face model ID.
    std::uint32_t member_key = 0;
};

struct FaceObservation {
    RecognitionStatus status;
    std::uint32_t face_id = 0;
    float score = 0.0f;
};

inline bool usable_live_face_box(int x1, int y1, int x2, int y2, int frame_width, int frame_height,
                                 int min_size_px = 36, int edge_margin_px = 0)
{
    if (frame_width <= 0 || frame_height <= 0 || x2 <= x1 || y2 <= y1) {
        return false;
    }
    const int w = x2 - x1;
    const int h = y2 - y1;
    return w >= min_size_px && h >= min_size_px
        && x1 >= edge_margin_px && y1 >= edge_margin_px
        && x2 <= frame_width - edge_margin_px && y2 <= frame_height - edge_margin_px;
}

class FaceMemberLookup {
public:
    virtual ~FaceMemberLookup() = default;
    // Resolve an enrolled face to a stable member key with a persistent upload identity.
    virtual std::optional<std::uint32_t> member_key(std::uint32_t face_id) const = 0;
};

enum class CheckInStatus { ignored, unrecognized, recorded, repeated, full, invalid_input, storage_error, member_disabled };

struct CheckInNotice {
    CheckInStatus status;
    std::uint32_t member_key;
    std::optional<Event> event;
};

class CheckInFeedback {
public:
    virtual ~CheckInFeedback() = default;
    virtual void notify(const CheckInNotice &notice) = 0;
};

// Notify at most once. Only a committed queue entry produces a recorded notice with an event.
CheckInStatus process_recognition(AttendanceQueue &queue, MemberStates &members, const RecognitionResult &recognition,
                                  std::uint64_t uptime_ms, CheckInFeedback &feedback);

CheckInStatus process_face_observation(AttendanceQueue &queue, MemberStates &members, const FaceMemberLookup &lookup,
                                       const FaceObservation &observation, std::uint64_t uptime_ms,
                                       CheckInFeedback &feedback);

} // namespace attendance
