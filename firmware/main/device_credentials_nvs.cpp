#include "device_credentials_nvs.hpp"

#include "nvs.h"

namespace attendance {
namespace {

constexpr auto cred_namespace = "att_cred";
constexpr auto id_key = "device_id";
constexpr auto token_key = "token";
constexpr auto binding_key = "binding_v1";

enum class ReadString { missing, found, error };

ReadString read_nvs_string(nvs_handle_t handle, const char *key, std::size_t max_len, std::string &out)
{
    std::size_t length = 0;
    const auto query = nvs_get_str(handle, key, nullptr, &length);
    if (query == ESP_ERR_NVS_NOT_FOUND) {
        return ReadString::missing;
    }
    if (query != ESP_OK || length <= 1 || length - 1 > max_len) {
        return ReadString::error;
    }
    std::string buffer(length, '\0');
    if (nvs_get_str(handle, key, buffer.data(), &length) != ESP_OK || length != buffer.size()) {
        return ReadString::error;
    }
    buffer.pop_back();
    out = std::move(buffer);
    return ReadString::found;
}

} // namespace

CredentialLoad NvsDeviceCredentialStore::load(DeviceCredentials &credentials)
{
    credentials = {};
    server_url_.clear();
    nvs_handle_t handle;
    const auto opened = nvs_open(cred_namespace, NVS_READONLY, &handle);
    if (opened == ESP_ERR_NVS_NOT_FOUND) {
        return CredentialLoad::missing;
    }
    if (opened != ESP_OK) {
        return CredentialLoad::error;
    }
    DeviceCredentials loaded;
    std::string binding;
    const auto binding_status = read_nvs_string(handle, binding_key, 1024, binding);
    if (binding_status != ReadString::missing) {
        nvs_close(handle);
        if (binding_status != ReadString::found) return CredentialLoad::error;
        const auto first = binding.find('\n');
        const auto second = first == std::string::npos ? first : binding.find('\n', first + 1);
        if (second == std::string::npos) return CredentialLoad::error;
        loaded = {binding.substr(0, first), binding.substr(first + 1, second - first - 1)};
        if (!loaded.valid()) return CredentialLoad::error;
        server_url_ = binding.substr(second + 1);
        credentials = std::move(loaded);
        return CredentialLoad::found;
    }
    const auto id_status = read_nvs_string(handle, id_key, DeviceCredentials::max_device_id_bytes, loaded.device_id);
    const auto token_status = read_nvs_string(handle, token_key, DeviceCredentials::max_token_bytes, loaded.device_token);
    nvs_close(handle);
    if (id_status == ReadString::missing && token_status == ReadString::missing) {
        return CredentialLoad::missing;
    }
    if (id_status != ReadString::found || token_status != ReadString::found || !loaded.valid()) {
        return CredentialLoad::error;
    }
    credentials = std::move(loaded);
    return CredentialLoad::found;
}

bool NvsDeviceCredentialStore::save(const DeviceCredentials &credentials)
{
    if (!credentials.valid()) {
        return false;
    }
    nvs_handle_t handle;
    if (nvs_open(cred_namespace, NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    const std::string binding = credentials.device_id + '\n' + credentials.device_token + '\n' + server_url_;
    const bool ok = nvs_set_str(handle, binding_key, binding.c_str()) == ESP_OK && nvs_commit(handle) == ESP_OK;
    nvs_close(handle);
    return ok;
}

bool NvsDeviceCredentialStore::clear()
{
    nvs_handle_t handle;
    const auto opened = nvs_open(cred_namespace, NVS_READWRITE, &handle);
    if (opened == ESP_ERR_NVS_NOT_FOUND) {
        return true;
    }
    if (opened != ESP_OK) {
        return false;
    }
    const bool ok = nvs_erase_all(handle) == ESP_OK && nvs_commit(handle) == ESP_OK;
    nvs_close(handle);
    return ok;
}

} // namespace attendance
