#include "attendance_members.hpp"

namespace attendance {

MemberRemoval remove_member(std::uint32_t member_key, MemberRemovalStore &members, MemberFaceStore &faces)
{
    if (member_key == 0) {
        return MemberRemoval::unknown;
    }
    switch (members.member_state(member_key)) {
    case MemberState::unknown:
        return MemberRemoval::unknown;
    case MemberState::removed:
        return MemberRemoval::removed;
    case MemberState::active:
        if (!members.save_removal_state(member_key, MemberState::removal_pending)) {
            return MemberRemoval::disable_failed;
        }
        break;
    case MemberState::removal_pending:
        break;
    case MemberState::storage_error:
    default:
        return MemberRemoval::disable_failed;
    }
    if (!faces.erase_member_face(member_key) || !members.save_removal_state(member_key, MemberState::removed)) {
        return MemberRemoval::retry_required;
    }
    return MemberRemoval::removed;
}

} // namespace attendance
