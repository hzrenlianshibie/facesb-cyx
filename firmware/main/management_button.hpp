#pragma once

#include "automatic_checkin.hpp"
#include "device_setup.hpp"

namespace attendance {

class ManagementButton {
public:
    static constexpr std::uint64_t debounce_ms = 40;
    static constexpr std::uint64_t hold_ms = 2000;

    // True once per deliberate long press. A key held at boot must first be released.
    bool update(bool pressed, std::uint64_t now_ms);

private:
    bool initialized_ = false;
    bool raw_pressed_ = false;
    bool stable_pressed_ = false;
    bool armed_ = false;
    bool sent_ = false;
    std::uint64_t raw_since_ms_ = 0;
    std::uint64_t pressed_since_ms_ = 0;
};

class CameraManagement {
public:
    CameraManagement(DeviceSetup &setup, AutomaticCheckIn &automatic) : setup_(setup), automatic_(automatic) {}

    void toggle(std::uint64_t now_ms);
    void open(std::uint64_t now_ms);
    void close(std::uint64_t now_ms);
    void poll(std::uint64_t now_ms);
    bool allowed(std::uint64_t now_ms) const { return setup_.management_open(now_ms); }

private:
    void synchronize(std::uint64_t now_ms);

    DeviceSetup &setup_;
    AutomaticCheckIn &automatic_;
    bool was_open_ = false;
    bool resume_automatic_ = true;
};

} // namespace attendance
