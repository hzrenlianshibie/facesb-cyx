#pragma once

#include "attendance_queue.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>

namespace attendance_test {

using attendance::AttendanceQueue;

inline void require(bool condition, const char *message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class FileFlash final : public attendance::QueueStorage {
public:
    FileFlash(const std::filesystem::path &path, std::size_t sectors, bool reset = true)
        : size_(sectors * AttendanceQueue::sector_size)
    {
        if (reset) {
            std::ofstream image(path, std::ios::binary | std::ios::trunc);
            std::array<char, AttendanceQueue::sector_size> erased;
            erased.fill(static_cast<char>(0xff));
            for (std::size_t sector = 0; sector < sectors; ++sector) {
                image.write(erased.data(), erased.size());
            }
            image.close();
            require(image.good(), "create flash image");
        }
        require(std::filesystem::file_size(path) == size_, "flash image size");
        stream_.open(path, std::ios::in | std::ios::out | std::ios::binary);
        require(stream_.is_open(), "open flash image");
    }

    std::size_t size() const override { return size_; }

    bool read(std::size_t offset, void *data, std::size_t length) override
    {
        if (offset > size_ || length > size_ - offset) {
            return false;
        }
        stream_.clear();
        stream_.seekg(static_cast<std::streamoff>(offset));
        return static_cast<bool>(stream_.read(static_cast<char *>(data), length));
    }

    bool program(std::size_t offset, const void *data, std::size_t length) override
    {
        std::array<std::uint8_t, 32> prior;
        if (offset % 16 != 0 || length % 16 != 0 || length > prior.size()
            || !read(offset, prior.data(), length)) {
            return false;
        }
        const auto *bytes = static_cast<const std::uint8_t *>(data);
        for (std::size_t byte = 0; byte < length; ++byte) {
            if ((prior[byte] & bytes[byte]) != bytes[byte]) {
                return false;
            }
        }
        if (writes_before_failure_ == 0) {
            writes_before_failure_ = -1;
            persist(offset, bytes, std::min(length, bytes_before_failure_));
            return false;
        }
        if (writes_before_failure_ > 0) {
            --writes_before_failure_;
        }
        return persist(offset, bytes, length);
    }

    bool erase_sector(std::size_t offset) override
    {
        if (offset % AttendanceQueue::sector_size != 0 || offset >= size_) {
            return false;
        }
        ++erase_calls;
        std::array<std::uint8_t, AttendanceQueue::sector_size> erased;
        erased.fill(0xff);
        if (bytes_before_erase_failure_) {
            persist(offset, erased.data(), std::min(*bytes_before_erase_failure_, erased.size()));
            bytes_before_erase_failure_.reset();
            return false;
        }
        return persist(offset, erased.data(), erased.size());
    }

    void interrupt_program(int writes_before_failure, std::size_t bytes_before_failure)
    {
        writes_before_failure_ = writes_before_failure;
        bytes_before_failure_ = bytes_before_failure;
    }

    void interrupt_erase(std::size_t bytes_written) { bytes_before_erase_failure_ = bytes_written; }

    std::size_t erase_calls = 0;

    void corrupt(std::size_t offset)
    {
        constexpr std::uint8_t zero = 0;
        require(persist(offset, &zero, 1), "damage flash byte for checksum test");
    }

private:
    bool persist(std::size_t offset, const std::uint8_t *data, std::size_t length)
    {
        stream_.clear();
        stream_.seekp(static_cast<std::streamoff>(offset));
        stream_.write(reinterpret_cast<const char *>(data), length);
        stream_.flush();
        return stream_.good();
    }

    std::fstream stream_;
    std::size_t size_;
    int writes_before_failure_ = -1;
    std::size_t bytes_before_failure_ = 0;
    std::optional<std::size_t> bytes_before_erase_failure_;
};

} // namespace attendance_test
