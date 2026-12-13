#include "device_commands_nvs.hpp"

#include "nvs.h"

namespace attendance {
namespace {
constexpr auto commands_namespace = "att_cmds";
constexpr auto commands_key = "done_ids";
}

bool NvsCommandHistoryStorage::read(std::vector<std::uint8_t> &bytes)
{
    bytes.clear();
    nvs_handle_t handle;
    const auto opened = nvs_open(commands_namespace, NVS_READONLY, &handle);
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
    if (nvs_open(commands_namespace, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    const bool published = nvs_set_blob(handle, commands_key, bytes.data(), bytes.size()) == ESP_OK
        && nvs_commit(handle) == ESP_OK;
    nvs_close(handle);
    return published;
}

} // namespace attendance
