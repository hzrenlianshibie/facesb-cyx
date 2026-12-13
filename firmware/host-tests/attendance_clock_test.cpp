#include "file_clock_anchors.hpp"
#include "file_flash.hpp"

#include <chrono>
#include <iostream>

namespace {

using namespace attendance;
using attendance_test::FileClockAnchors;
using attendance_test::require;

constexpr std::int64_t utc_ms = 1796518800123LL;

void check_boot_boundaries(const std::filesystem::path &directory)
{
    const Event older{1, 40, 0, 1000};
    const Event before_sync{1, 41, 0, 1000};
    const Event at_sync{2, 41, 1, 3000};
    const Event after_sync{3, 41, 2, 4250};
    EventTime time;
    {
        FileClockAnchors store(directory);
        AttendanceClock clock(store, 41);
        require(clock.event_time(before_sync, time) && time.state == TimeState::untrusted,
                "before the first anchor exists, time is untrusted");
        require(clock.synchronize(3000, utc_ms), "save the current boot anchor");
        require(clock.event_time(before_sync, time) && time.state == TimeState::backfilled
                    && time.utc_ms == utc_ms - 2000, "subtract uptime elapsed since the earlier event");
        require(clock.event_time(at_sync, time) && time.state == TimeState::synced && time.utc_ms == utc_ms,
                "the anchor's own uptime is synced");
        require(clock.event_time(after_sync, time) && time.state == TimeState::synced
                    && time.utc_ms == utc_ms + 1250, "add elapsed uptime for later events");
        require(clock.synchronize(4500, utc_ms + 9000), "a later sample keeps the first anchor");
    }
    {
        FileClockAnchors reopened(directory);
        AttendanceClock next_boot(reopened, 42);
        require(next_boot.synchronize(3000, utc_ms + 60000), "save a different anchor for the next boot");
        require(next_boot.event_time(older, time) && time.state == TimeState::untrusted,
                "a boot without its own anchor cannot borrow a later anchor");
        require(next_boot.event_time(before_sync, time) && time.state == TimeState::backfilled
                    && time.utc_ms == utc_ms - 2000, "keep previously backfilled time after reboot");
        require(next_boot.event_time(after_sync, time) && time.state == TimeState::synced
                    && time.utc_ms == utc_ms + 1250, "keep previously synced time after reboot");
    }
}

void check_storage_failures(const std::filesystem::path &directory)
{
    const auto missing_directory = directory / "not-created";
    FileClockAnchors unavailable(missing_directory);
    AttendanceClock clock(unavailable, 50);
    const Event event{1, 50, 0, 1100};
    EventTime time;
    require(!clock.synchronize(1000, utc_ms), "failed save cannot establish an anchor");
    require(clock.event_time(event, time) && time.state == TimeState::untrusted,
            "unsaved anchor never yields a trusted time");
    FileClockAnchors store(directory);
    AttendanceClock recovered(store, 51);
    require(!recovered.synchronize(1000, -1), "reject wall time outside the supported range");
    {
        std::ofstream damaged(directory / "boot-51.anchor");
        damaged << "not a clock anchor\n";
    }
    require(!recovered.event_time({1, 51, 0, 1100}, time), "report a read failure for a corrupted anchor");
    require(!recovered.synchronize(1000, utc_ms), "do not silently replace a corrupt anchor");
}

void check_date_formats(const std::filesystem::path &directory)
{
    require(format_occurred_at(utc_ms) == "2026-12-06T01:00:00.123Z", "UTC millisecond formatting");
    const auto leap = parse_server_time("2024-03-01T07:59:59.007+08:00");
    require(leap && format_occurred_at(*leap) == "2024-02-29T23:59:59.007Z", "handle leap day across a zone offset");
    const auto max_time = parse_server_time("9998-12-31T23:59:59.999Z");
    require(max_time && format_occurred_at(*max_time) == "9998-12-31T23:59:59.999Z"
                && format_occurred_at(*max_time + 1).empty(), "enforce the service's occurrence-time limit");
    require(format_occurred_at(0) == "1970-01-01T00:00:00.000Z", "format the Unix epoch");
    FileClockAnchors store(directory);
    AttendanceClock clock(store, 52);
    require(clock.synchronize(3000, 1000), "save the early clock sample");
    EventTime time;
    require(clock.event_time({1, 52, 0, 1000}, time) && time.state == TimeState::untrusted,
            "do not send an extrapolated timestamp before the supported epoch");
}

} // namespace

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "supply a directory for the simulated clock storage");
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto directory = std::filesystem::path(argv[1]) / std::to_string(nonce);
        std::filesystem::create_directories(directory);
        check_boot_boundaries(directory);
        check_storage_failures(directory);
        check_date_formats(directory);
        std::cout << "PASS clock states, same-boot backfill, reboot isolation, storage failures, and UTC formatting\n";
    } catch (const std::exception &error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
