#pragma once

#include <cstdint>

namespace attendance {

class UploadRetry {
public:
    bool ready(bool connected, std::uint64_t uptime_ms);
    void failed(std::uint64_t uptime_ms, std::uint32_t jitter_seed);
    void succeeded();

private:
    static constexpr std::uint32_t first_delay_ms = 1000;
    static constexpr std::uint32_t max_delay_ms = 600000;

    std::uint64_t failed_at_ms_ = 0;
    std::uint32_t delay_ms_ = 0;
    std::uint32_t next_base_ms_ = first_delay_ms;
    bool was_connected_ = false;
};

} // namespace attendance
