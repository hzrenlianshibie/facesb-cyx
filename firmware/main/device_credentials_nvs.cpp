#include "device_credentials_nvs.hpp"

#include "nvs.h"

namespace attendance {
namespace {

constexpr auto cred_namespace = "att_cred";
constexpr auto id_key = "device_id";
constexpr auto token_key = "token";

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
    nvs_handle_t handle;
    const auto opened = nvs_open(cred_namespace, NVS_READONLY, &handle);
    if (opened == ESP_ERR_NVS_NOT_FOUND) {
        return CredentialLoad::missing;
    }
    if (opened != ESP_OK) {
        return CredentialLoad::error;
    }
    DeviceCredentials loaded;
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
    const bool ok = nvs_set_str(handle, id_key, credentials.device_id.c_str()) == ESP_OK
        && nvs_set_str(handle, token_key, credentials.device_token.c_str()) == ESP_OK
        && nvs_commit(handle) == ESP_OK;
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
