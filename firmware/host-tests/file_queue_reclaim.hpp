#pragma once

#include "attendance_queue.hpp"

#include <filesystem>
#include <fstream>

namespace attendance_test {

class FileQueueReclaim final : public attendance::QueueReclaimStore {
public:
    enum class Failure { none, intent_write, final_write, final_result };

    explicit FileQueueReclaim(const std::filesystem::path &path) : path_(path) {}

    bool read(attendance::QueueReclaimState &state) override
    {
        std::error_code error;
        if (!std::filesystem::exists(path_, error)) {
            state = {};
            return !error;
        }
        std::ifstream file(path_);
        attendance::QueueReclaimState parsed;
        if (!(file >> parsed.first_slot >> parsed.erase_pending)) {
            return false;
        }
        file >> std::ws;
        if (!file.eof()) {
            return false;
        }
        state = parsed;
        return true;
    }

    bool write(const attendance::QueueReclaimState &state) override
    {
        if ((state.erase_pending && next_failure == Failure::intent_write)
            || (!state.erase_pending && next_failure == Failure::final_write)) {
            next_failure = Failure::none;
            return false;
        }
        auto temp = path_;
        temp += ".tmp";
        std::ofstream file(temp);
        file << state.first_slot << '\n' << state.erase_pending << '\n';
        file.close();
        if (!file.good()) {
            return false;
        }
        std::error_code error;
        std::filesystem::rename(temp, path_, error);
        if (!state.erase_pending && next_failure == Failure::final_result) {
            next_failure = Failure::none;
            return false;
        }
        return !error;
    }

    Failure next_failure = Failure::none;

private:
    std::filesystem::path path_;
};

} // namespace attendance_test
