#pragma once

#include "device_credentials.hpp"

namespace attendance {

class NvsDeviceCredentialStore final : public DeviceCredentialStore {
public:
    CredentialLoad load(DeviceCredentials &credentials) override;
    bool save(const DeviceCredentials &credentials) override;
    bool clear() override;
};

} // namespace attendance
