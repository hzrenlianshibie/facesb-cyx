#include "device_credentials.hpp"

#include <algorithm>
#include <memory>

#include "cJSON.h"

namespace attendance {
namespace {

constexpr std::size_t max_binding_code_bytes = 128;

using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
using JsonText = std::unique_ptr<char, decltype(&cJSON_free)>;

bool valid_token_text(std::string_view text, std::size_t max_len)
{
    if (text.empty() || text.size() > max_len) {
        return false;
    }
    return std::all_of(text.begin(), text.end(), [](unsigned char ch) { return ch > ' ' && ch < 0x7f; });
}

const cJSON *unique_field(const cJSON *object, std::string_view name)
{
    const cJSON *value = nullptr;
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, object) {
        if (item->string && name == item->string) {
            if (value) {
                return nullptr;
            }
            value = item;
        }
    }
    return value;
}

std::string_view string_field(const cJSON *object, std::string_view name)
{
    const cJSON *field = unique_field(object, name);
    return cJSON_IsString(field) ? std::string_view(field->valuestring) : std::string_view{};
}

} // namespace

bool DeviceCredentials::valid() const
{
    return valid_token_text(device_id, max_device_id_bytes) && valid_token_text(device_token, max_token_bytes);
}

const char *activation_status_name(ActivationStatus status)
{
    switch (status) {
    case ActivationStatus::activated: return "activated";
    case ActivationStatus::invalid_input: return "invalid_input";
    case ActivationStatus::no_reply: return "no_reply";
    case ActivationStatus::invalid_or_expired_code: return "invalid_or_expired_code";
    case ActivationStatus::http_error: return "http_error";
    case ActivationStatus::invalid_reply: return "invalid_reply";
    case ActivationStatus::storage_error: return "storage_error";
    }
    return "unknown";
}

ActivationStatus activate_device(std::string_view device_id, std::string_view binding_code,
                                 ActivationTransport &transport, DeviceCredentialStore &store,
                                 DeviceCredentials &saved)
{
    if (!valid_token_text(device_id, DeviceCredentials::max_device_id_bytes)
        || !valid_token_text(binding_code, max_binding_code_bytes)) {
        return ActivationStatus::invalid_input;
    }

    Json request(cJSON_CreateObject(), cJSON_Delete);
    std::string id_owned(device_id.begin(), device_id.end());
    std::string code_owned(binding_code.begin(), binding_code.end());
    if (!request || !cJSON_AddStringToObject(request.get(), "device_id", id_owned.c_str())
        || !cJSON_AddStringToObject(request.get(), "binding_code", code_owned.c_str())) {
        return ActivationStatus::invalid_input;
    }
    JsonText payload(cJSON_PrintUnformatted(request.get()), cJSON_free);
    if (!payload) {
        return ActivationStatus::invalid_input;
    }

    const auto response = transport.post_activate(device_activate_path, payload.get());
    if (response.status_code == 0) {
        return ActivationStatus::no_reply;
    }
    if (response.status_code == 403) {
        return ActivationStatus::invalid_or_expired_code;
    }
    if (response.status_code == 422) {
        return ActivationStatus::invalid_input;
    }
    if (response.status_code != 200) {
        return ActivationStatus::http_error;
    }
    if (response.body.empty() || response.body.find('\0') != std::string::npos) {
        return ActivationStatus::invalid_reply;
    }

    Json reply(cJSON_ParseWithLengthOpts(response.body.c_str(), response.body.size() + 1, nullptr, true), cJSON_Delete);
    if (!cJSON_IsObject(reply.get())) {
        return ActivationStatus::invalid_reply;
    }
    const auto reply_device = string_field(reply.get(), "device_id");
    const auto token_type = string_field(reply.get(), "token_type");
    const auto token = string_field(reply.get(), "device_token");
    DeviceCredentials candidate{std::string(reply_device), std::string(token)};
    if (reply_device != device_id || token_type != "Bearer" || !candidate.valid()) {
        return ActivationStatus::invalid_reply;
    }
    if (!store.save(candidate)) {
        return ActivationStatus::storage_error;
    }
    saved = std::move(candidate);
    return ActivationStatus::activated;
}

} // namespace attendance
