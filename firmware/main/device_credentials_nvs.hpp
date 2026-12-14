#pragma once

#include "device_credentials.hpp"

namespace attendance {

class NvsDeviceCredentialStore final : public DeviceCredentialStore {
public:
    CredentialLoad load(DeviceCredentials &credentials) override;
    bool save(const DeviceCredentials &credentials) override;
    bool clear() override;
    void bind_server(const std::string &url) { server_url_ = url; }
    const std::string &server_url() const { return server_url_; }
private:
    std::string server_url_;
};

} // namespace attendance
