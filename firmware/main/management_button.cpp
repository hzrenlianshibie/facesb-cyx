#include "management_button.hpp"

namespace attendance {

bool ManagementButton::update(bool pressed, std::uint64_t now_ms)
{
    if (!initialized_) {
        initialized_ = true;
        raw_pressed_ = stable_pressed_ = pressed;
        armed_ = !pressed;
        raw_since_ms_ = pressed_since_ms_ = now_ms;
    }
    if (pressed != raw_pressed_) {
        raw_pressed_ = pressed;
        raw_since_ms_ = now_ms;
    }
    if (raw_pressed_ != stable_pressed_ && now_ms - raw_since_ms_ >= debounce_ms) {
        stable_pressed_ = raw_pressed_;
        if (stable_pressed_) {
            pressed_since_ms_ = now_ms;
        } else {
            armed_ = true;
            sent_ = false;
        }
    }
    if (raw_pressed_ && stable_pressed_ && armed_ && !sent_ && now_ms - pressed_since_ms_ >= hold_ms) {
        sent_ = true;
        return true;
    }
    return false;
}

void CameraManagement::toggle(std::uint64_t now_ms)
{
    poll(now_ms);
    if (allowed(now_ms)) {
        close(now_ms);
    } else {
        open(now_ms);
    }
}

void CameraManagement::open(std::uint64_t now_ms)
{
    poll(now_ms);
    setup_.open_management(now_ms);
    synchronize(now_ms);
}

void CameraManagement::close(std::uint64_t now_ms)
{
    setup_.close_management(now_ms);
    synchronize(now_ms);
}

void CameraManagement::poll(std::uint64_t now_ms)
{
    setup_.poll(now_ms);
    synchronize(now_ms);
}

void CameraManagement::synchronize(std::uint64_t now_ms)
{
    const bool opened = allowed(now_ms);
    if (opened && !was_open_) {
        resume_automatic_ = automatic_.enabled();
        automatic_.set_enabled(false);
    } else if (!opened && was_open_) {
        automatic_.set_enabled(resume_automatic_);
    }
    was_open_ = opened;
}

} // namespace attendance
