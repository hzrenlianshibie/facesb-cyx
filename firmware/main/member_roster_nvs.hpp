#pragma once

#include "member_roster.hpp"

namespace attendance {

// Initialize NVS before opening the roster.
class NvsMemberRosterStorage final : public MemberRosterStorage {
public:
    bool read(std::vector<std::uint8_t> &bytes) override;
    bool write(const std::vector<std::uint8_t> &bytes) override;
};

} // namespace attendance
