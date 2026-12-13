#pragma once

#include <cstdint>

namespace attendance {

enum class MemberState { active, removal_pending, removed, unknown, storage_error };

class MemberStates {
public:
    virtual ~MemberStates() = default;
    virtual MemberState member_state(std::uint32_t member_key) = 0;
};

class MemberRemovalStore : public MemberStates {
public:
    // Persist the removal state while keeping the member key and its historical upload identity.
    virtual bool save_removal_state(std::uint32_t member_key, MemberState state) = 0;
};

class MemberFaceStore {
public:
    virtual ~MemberFaceStore() = default;
    // Success means the member no longer has a stored face, including after an interrupted removal.
    virtual bool erase_member_face(std::uint32_t member_key) = 0;
};

enum class MemberRemoval { removed, unknown, disable_failed, retry_required };

// Apply on the same device loop as recognition. Replaying a request for the same member is safe.
MemberRemoval remove_member(std::uint32_t member_key, MemberRemovalStore &members, MemberFaceStore &faces);

} // namespace attendance
