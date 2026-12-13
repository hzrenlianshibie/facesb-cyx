#pragma once

#include "attendance_upload.hpp"

#include <cstddef>
#include <string>
#include <string_view>

namespace attendance {

inline constexpr std::string_view device_activate_path = "/api/v1/device/activate";

struct DeviceCredentials {
    static constexpr std::size_t max_device_id_bytes = 64;
    static constexpr std::size_t max_token_bytes = 128;

    std::string device_id;
    std::string device_token;

    bool valid() const;
};

enum class CredentialLoad { missing, found, error };

class DeviceCredentialStore {
public:
    virtual ~DeviceCredentialStore() = default;
    virtual CredentialLoad load(DeviceCredentials &credentials) = 0;
    virtual bool save(const DeviceCredentials &credentials) = 0;
    virtual bool clear() = 0;
};

class ActivationTransport {
public:
    virtual ~ActivationTransport() = default;
    virtual UploadResponse post_activate(std::string_view path, std::string_view body) = 0;
};

enum class ActivationStatus {
    activated,
    invalid_input,
    no_reply,
    invalid_or_expired_code,
    http_error,
    invalid_reply,
    storage_error,
};

const char *activation_status_name(ActivationStatus status);

ActivationStatus activate_device(std::string_view device_id, std::string_view binding_code,
                                 ActivationTransport &transport, DeviceCredentialStore &store,
                                 DeviceCredentials &saved);

} // namespace attendance
