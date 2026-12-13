#pragma once

#include "attendance_checkin.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace attendance {

enum class FaceBank : std::uint8_t { none, first, second };

struct RosterMember {
    std::uint32_t key;
    std::uint32_t face_id;
    std::string user_id;
    std::string spoken_name;
    MemberState state = MemberState::active;
    FaceBank bank = FaceBank::none;
};

struct RosterSyncItem {
    std::string user_id;
    std::string spoken_name;
};

class MemberRosterStorage {
public:
    virtual ~MemberRosterStorage() = default;
    // An empty, successful read represents an uninitialized roster.
    virtual bool read(std::vector<std::uint8_t> &bytes) = 0;
    virtual bool write(const std::vector<std::uint8_t> &bytes) = 0;
};

class MemberRoster final : public MemberRemovalStore, public FaceMemberLookup {
public:
    // The site has 17 members. Reserve two more slots for legacy demo identities.
    static constexpr std::size_t max_members = 19;
    static constexpr std::size_t max_text_bytes = 64;
    static constexpr std::size_t max_encoded_bytes = 2 + max_members * (12 + 2 * max_text_bytes);

    explicit MemberRoster(MemberRosterStorage &storage) : storage_(storage) {}
    bool open();
    bool add_identity(RosterMember member);
    bool activate_face(std::uint32_t key, FaceBank bank);
    bool sync_from_server(const std::vector<RosterSyncItem> &remote_members);

    const RosterMember *find(std::uint32_t key) const;
    const RosterMember *find_by_user_id(std::string_view user_id) const;
    const std::vector<RosterMember> &entries() const { return entries_; }
    std::string_view upload_id(std::uint32_t key) const;
    std::optional<std::uint32_t> member_key(std::uint32_t face_id) const override;
    MemberState member_state(std::uint32_t key) override;
    bool save_removal_state(std::uint32_t key, MemberState next) override;
    bool healthy() const { return healthy_; }

private:
    bool publish(std::vector<RosterMember> entries);

    MemberRosterStorage &storage_;
    std::vector<RosterMember> entries_;
    bool healthy_ = false;
};

} // namespace attendance
