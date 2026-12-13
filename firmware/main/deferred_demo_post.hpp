#pragma once

#include "attendance_upload.hpp"

#include <optional>
#include <string_view>

namespace attendance {

// One background HTTP task. begin() copies the request and returns before the server replies.
class DeferredDemoPost {
public:
    bool begin(std::string_view path, std::string_view body, std::string_view bearer_token = "demo-terminal-key");
    std::optional<UploadResponse> poll();
};

} // namespace attendance
