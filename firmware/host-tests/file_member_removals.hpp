#pragma once

#include "attendance_members.hpp"
#include "file_flash.hpp"

#include <utility>

namespace attendance_test {

class FileMemberRemovals final : public attendance::MemberRemovalStore {
public:
    explicit FileMemberRemovals(std::filesystem::path directory) : directory_(std::move(directory))
    {
        std::filesystem::create_directories(directory_);
    }

    attendance::MemberState member_state(std::uint32_t member_key) override
    {
        using attendance::MemberState;
        if (member_key != 1 && member_key != 2 && member_key != 99) {
            return MemberState::unknown;
        }
        if (fail_reads) {
            return MemberState::storage_error;
        }
        const auto path = member_file(member_key);
        std::error_code error;
        if (!std::filesystem::exists(path, error)) {
            return error ? MemberState::storage_error : MemberState::active;
        }
        std::ifstream file(path, std::ios::binary);
        switch (file.get()) {
        case 'P': return MemberState::removal_pending;
        case 'R': return MemberState::removed;
        default: return MemberState::storage_error;
        }
    }

    bool save_removal_state(std::uint32_t member_key, attendance::MemberState state) override
    {
        using attendance::MemberState;
        if (state == failed_write || (state != MemberState::removal_pending && state != MemberState::removed)) {
            return false;
        }
        std::ofstream file(member_file(member_key), std::ios::binary | std::ios::trunc);
        file.put(state == MemberState::removal_pending ? 'P' : 'R');
        file.close();
        return file.good();
    }

    bool fail_reads = false;
    std::optional<attendance::MemberState> failed_write;

private:
    std::filesystem::path member_file(std::uint32_t member_key) const
    {
        return directory_ / ("member-" + std::to_string(member_key));
    }

    std::filesystem::path directory_;
};

class SimulatedFaceRemoval final : public attendance::MemberFaceStore {
public:
    explicit SimulatedFaceRemoval(attendance::MemberStates &members) : members_(members) {}

    bool erase_member_face(std::uint32_t member_key) override
    {
        require(members_.member_state(member_key) == attendance::MemberState::removal_pending,
                "persist the pending removal before touching the face data");
        ++attempts;
        if (fail_erase) {
            return false;
        }
        feature_present = false;
        return true;
    }

    bool fail_erase = false;
    bool feature_present = true;
    unsigned attempts = 0;

private:
    attendance::MemberStates &members_;
};

} // namespace attendance_test
