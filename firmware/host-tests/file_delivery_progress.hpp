#pragma once

#include "attendance_upload.hpp"

#include <charconv>
#include <filesystem>
#include <fstream>

namespace attendance_test {

class FileDeliveryProgress {
public:
    enum class Failure { none, before_commit, after_commit };

    explicit FileDeliveryProgress(const std::filesystem::path &directory) : directory_(directory) {}

    bool read_cursor(std::size_t &cursor) const
    {
        constexpr std::string_view prefix = "delivery-";
        constexpr std::string_view suffix = ".txt";
        std::size_t latest = 0;
        std::error_code error;
        for (auto entry = std::filesystem::directory_iterator(directory_, error);
             !error && entry != std::filesystem::directory_iterator{}; entry.increment(error)) {
            const auto name = entry->path().filename().string();
            if (name.size() <= prefix.size() + suffix.size() || name.compare(0, prefix.size(), prefix) != 0
                || name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) {
                continue;
            }
            std::size_t candidate = 0;
            const char *digits = name.data() + prefix.size();
            const char *end = name.data() + name.size() - suffix.size();
            const auto parsed = std::from_chars(digits, end, candidate);
            if (parsed.ec != std::errc{} || parsed.ptr != end || candidate == 0) {
                return false;
            }
            if (candidate > latest) {
                latest = candidate;
            }
        }
        if (error) {
            return false;
        }
        if (latest != 0) {
            std::ifstream file(path_for(latest));
            std::string line;
            if (!std::getline(file, line) || line != std::to_string(latest)) {
                return false;
            }
            while (std::getline(file, line) && line != "END") {
            }
            if (line != "END") {
                return false;
            }
        }
        cursor = latest;
        return true;
    }

    bool save(const attendance::UploadDelivery &delivery)
    {
        const auto target = path_for(delivery.next_cursor);
        auto temp = target;
        temp += ".tmp";

        std::ofstream file(temp);
        file << delivery.next_cursor << '\n' << delivery.server_time_ms << '\n';
        for (const auto &receipt : delivery.receipts) {
            file << receipt.event_id << '\t' << static_cast<int>(receipt.status) << '\t' << receipt.reason << '\n';
        }
        file << "END\n";
        file.close();
        const auto failure = next_failure;
        next_failure = Failure::none;
        if (!file.good() || failure == Failure::before_commit) {
            return false;
        }
        std::error_code error;
        std::filesystem::rename(temp, target, error);
        return !error && failure != Failure::after_commit;
    }

    Failure next_failure = Failure::none;

private:
    std::filesystem::path path_for(std::size_t cursor) const
    {
        return directory_ / ("delivery-" + std::to_string(cursor) + ".txt");
    }

    std::filesystem::path directory_;
};

} // namespace attendance_test
