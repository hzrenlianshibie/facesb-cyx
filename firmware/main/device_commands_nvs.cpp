#include "device_commands_nvs.hpp"

#include "nvs.h"
#include "mbedtls/sha256.h"
#include <array>
#include <cstdio>

namespace attendance {
namespace {
constexpr auto commands_key = "done_ids";
}

void NvsCommandHistoryStorage::scope(std::string_view server, std::string_view device_id)
{
    if (server.empty()) return;
    const std::string identity = std::string(server) + '\n' + std::string(device_id);
    std::array<unsigned char, 32> hash{};
    mbedtls_sha256(reinterpret_cast<const unsigned char *>(identity.data()), identity.size(), hash.data(), 0);
    char name[16] = "cmd";
    for (std::size_t i = 0; i < 6; ++i) std::snprintf(name + 3 + i * 2, 3, "%02x", hash[i]);
    namespace_ = name;
}

bool NvsCommandHistoryStorage::read(std::vector<std::uint8_t> &bytes)
{
    bytes.clear();
    nvs_handle_t handle;
    const auto opened = nvs_open(namespace_.c_str(), NVS_READONLY, &handle);
    if (opened == ESP_ERR_NVS_NOT_FOUND) {
        return true;
    }
    if (opened != ESP_OK) {
        return false;
    }
    std::size_t length = 0;
    const auto length_result = nvs_get_blob(handle, commands_key, nullptr, &length);
    bool valid = length_result == ESP_ERR_NVS_NOT_FOUND;
    if (length_result == ESP_OK && length != 0 && length <= CompletedCommandLog::max_encoded_bytes) {
        bytes.resize(length);
        valid = nvs_get_blob(handle, commands_key, bytes.data(), &length) == ESP_OK && length == bytes.size();
    }
    nvs_close(handle);
    return valid;
}

bool NvsCommandHistoryStorage::write(const std::vector<std::uint8_t> &bytes)
{
    nvs_handle_t handle;
    if (nvs_open(namespace_.c_str(), NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    const bool published = nvs_set_blob(handle, commands_key, bytes.data(), bytes.size()) == ESP_OK
        && nvs_commit(handle) == ESP_OK;
    nvs_close(handle);
    return published;
}

} // namespace attendance
