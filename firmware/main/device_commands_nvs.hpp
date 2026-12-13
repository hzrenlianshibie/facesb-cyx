#pragma once

#include "device_commands.hpp"

namespace attendance {

class NvsCommandHistoryStorage final : public CommandHistoryStorage {
public:
    bool read(std::vector<std::uint8_t> &bytes) override;
    bool write(const std::vector<std::uint8_t> &bytes) override;
};

} // namespace attendance
