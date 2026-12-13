#pragma once

#include "attendance_clock.hpp"

#include <filesystem>
#include <fstream>

namespace attendance_test {

class FileClockAnchors final : public attendance::ClockAnchorStore {
public:
    explicit FileClockAnchors(const std::filesystem::path &directory) : directory_(directory) {}

    bool read(std::uint32_t boot_id, std::optional<attendance::ClockAnchor> &anchor) override
    {
        anchor.reset();
        std::error_code error;
        const auto path = path_for(boot_id);
        if (!std::filesystem::exists(path, error)) {
            return !error;
        }
        std::ifstream file(path);
        attendance::ClockAnchor value;
        if (!(file >> value.uptime_ms >> value.utc_ms)) {
            return false;
        }
        file >> std::ws;
        if (!file.eof()) {
            return false;
        }
        anchor = value;
        return true;
    }

    bool save(std::uint32_t boot_id, const attendance::ClockAnchor &anchor) override
    {
        const auto target = path_for(boot_id);
        auto temp = target;
        temp += ".tmp";
        std::ofstream file(temp);
        file << anchor.uptime_ms << '\n' << anchor.utc_ms << '\n';
        file.close();
        if (!file.good()) {
            return false;
        }
        std::error_code error;
        std::filesystem::rename(temp, target, error);
        return !error;
    }

private:
    std::filesystem::path path_for(std::uint32_t boot_id) const
    {
        return directory_ / ("boot-" + std::to_string(boot_id) + ".anchor");
    }

    std::filesystem::path directory_;
};

} // namespace attendance_test
