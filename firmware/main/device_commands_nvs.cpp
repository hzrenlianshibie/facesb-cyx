#include "device_commands_nvs.hpp"

#include "nvs.h"
#include <cstdio>

namespace attendance {
namespace {
constexpr auto commands_key = "done_ids";
}

void NvsCommandHistoryStorage::scope(std::string_view server, std::string_view device_id)
{
    if (server.empty()) return;
    const std::string identity = std::string(server) + '\n' + std::string(device_id);
    // NVS namespaces allow just 15 characters. A stable 56-bit suffix distinguishes server/device pairs.
    std::uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char byte : identity) {
        hash = (hash ^ byte) * 1099511628211ULL;
    }
    char name[16]{};
    std::snprintf(name, sizeof(name), "c%014llx", static_cast<unsigned long long>(hash & 0x00ffffffffffffffULL));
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
