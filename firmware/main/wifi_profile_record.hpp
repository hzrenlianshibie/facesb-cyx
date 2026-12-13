#pragma once

#include "device_setup.hpp"

#include <array>
#include <cstring>

namespace attendance {

// The SSID and passphrase are replaced together as one versioned NVS value.
struct WifiProfileRecord {
    static constexpr std::uint8_t version = 1;
    static constexpr std::size_t header_size = 3;
    std::array<std::uint8_t, header_size + WifiProfile::max_ssid_bytes + WifiProfile::max_password_bytes> bytes{};
    std::size_t size = 0;

    static std::optional<WifiProfileRecord> encode(const WifiProfile &profile)
    {
        if (!profile.valid()) {
            return std::nullopt;
        }
        WifiProfileRecord record;
        record.bytes[0] = version;
        record.bytes[1] = static_cast<std::uint8_t>(profile.ssid.size());
        record.bytes[2] = static_cast<std::uint8_t>(profile.password.size());
        auto *payload = record.bytes.data() + header_size;
        std::memcpy(payload, profile.ssid.data(), profile.ssid.size());
        std::memcpy(payload + profile.ssid.size(), profile.password.data(), profile.password.size());
        record.size = header_size + profile.ssid.size() + profile.password.size();
        return record;
    }

    std::optional<WifiProfile> decode() const
    {
        if (size < header_size || size > bytes.size() || bytes[0] != version) {
            return std::nullopt;
        }
        const std::size_t ssid_size = bytes[1];
        const std::size_t password_size = bytes[2];
        if (size != header_size + ssid_size + password_size) {
            return std::nullopt;
        }
        const auto *payload = reinterpret_cast<const char *>(bytes.data() + header_size);
        WifiProfile profile{std::string(payload, ssid_size), std::string(payload + ssid_size, password_size)};
        if (!profile.valid()) {
            return std::nullopt;
        }
        return profile;
    }
};

} // namespace attendance
