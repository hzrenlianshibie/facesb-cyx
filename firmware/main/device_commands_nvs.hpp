#pragma once

#include "device_commands.hpp"

namespace attendance {

class NvsCommandHistoryStorage final : public CommandHistoryStorage {
public:
    void scope(std::string_view server, std::string_view device_id);
    bool read(std::vector<std::uint8_t> &bytes) override;
    bool write(const std::vector<std::uint8_t> &bytes) override;
private:
    std::string namespace_ = "att_cmds";
};

} // namespace attendance
