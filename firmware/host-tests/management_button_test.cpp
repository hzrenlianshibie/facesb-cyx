#include "management_button.hpp"
#include "file_flash.hpp"

#include <iostream>

namespace {
using namespace attendance;
using attendance_test::require;

class Profiles final : public WifiProfileStore {
public:
    WifiProfileLoad load(WifiProfile &) override { return WifiProfileLoad::missing; }
    bool save(const WifiProfile &) override { return true; }
};

class Station final : public WifiStation {
public:
    bool connect(const WifiProfile &, std::uint64_t) override { return true; }
    void stop() override { ++stops; }
    unsigned stops = 0;
};

class Members final : public LocalMemberActions {
public:
    MemberActionResult perform(MemberAction, std::uint32_t) override
    {
        ++calls;
        return MemberActionResult::ok;
    }
    unsigned calls = 0;
};

void check_long_press()
{
    ManagementButton button;
    require(!button.update(true, 0) && !button.update(true, 5000), "boot-held key cannot open management");
    require(!button.update(false, 5100) && !button.update(false, 5140), "release boot-held key");
    require(!button.update(true, 5200) && !button.update(false, 5220) && !button.update(true, 5230)
                && !button.update(true, 5269), "contact bounce cannot establish a stable press");
    require(!button.update(true, 5270) && !button.update(true, 7269) && button.update(true, 7270),
            "toggle exactly once after a debounced two-second hold");
    require(!button.update(true, 15000), "a held button cannot toggle repeatedly");
    require(!button.update(false, 15100) && !button.update(false, 15140), "release after a successful long press");
    require(!button.update(true, 15200) && !button.update(true, 15240) && !button.update(false, 15300)
                && !button.update(false, 15340) && !button.update(false, 20000), "a short press never toggles");
    require(!button.update(true, 20100) && !button.update(true, 20140) && button.update(true, 22140),
            "a fresh long press can close management");
    std::cout << "PASS BOOT startup hold, debounce, short press, long press, and release before a second toggle\n";
}

void check_management()
{
    Profiles profiles;
    Station station;
    Members members;
    DeviceSetup setup(profiles, station, members);
    AutomaticCheckIn automatic;
    CameraManagement management(setup, automatic);
    setup.start(0);
    require(!management.allowed(0) && automatic.enabled()
                && setup.manage_member(MemberAction::enroll, 7, 0) == MemberActionResult::management_closed,
            "boot starts with attendance enabled and administration locked");
    management.toggle(2000);
    require(setup.management_remaining_ms(2000) == DeviceSetup::management_window_ms
                && setup.management_remaining_ms(2500) == DeviceSetup::management_window_ms - 500,
            "diagnostics show the actual remaining management window");
    require(management.allowed(2000) && !automatic.enabled() && !automatic.capture_due(2400),
            "management pauses automatic attendance");
    require(setup.manage_member(MemberAction::enroll, 7, 2500) == MemberActionResult::ok && members.calls == 1,
            "allow member administration only in the local window");
    require(setup.configure_wifi({"Demo", "demo-only-pass"}, 2600) == WifiRequest::accepted, "start a new profile trial");
    management.toggle(3000);
    require(!management.allowed(3000) && automatic.enabled() && setup.wifi_change() == WifiChange::cancelled,
            "manual exit cancels the Wi-Fi trial and restores attendance");
    management.open(4000);
    management.poll(4000 + DeviceSetup::management_window_ms - 1);
    require(management.allowed(4000 + DeviceSetup::management_window_ms - 1) && !automatic.enabled(),
            "keep the window until its exact timeout");
    management.poll(4000 + DeviceSetup::management_window_ms);
    require(setup.management_remaining_ms(4000 + DeviceSetup::management_window_ms) == 0,
            "expired management windows display zero remaining time");
    require(!management.allowed(4000 + DeviceSetup::management_window_ms) && automatic.enabled()
                && setup.manage_member(MemberAction::remove, 7, 4000 + DeviceSetup::management_window_ms)
                    == MemberActionResult::management_closed && members.calls == 1,
            "timeout restores attendance and blocks a queued late administration request");
    automatic.set_enabled(false);
    management.open(400000);
    management.close(400100);
    require(!automatic.enabled(), "restore an existing explicit attendance pause after maintenance");
    std::cout << "PASS management pause, member gate, Wi-Fi cancellation, expiry, and restoration\n";
}
}

int main()
{
    try {
        check_long_press();
        check_management();
    } catch (const std::exception &error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
