#include "file_flash.hpp"

#include <filesystem>
#include <iostream>
#include <vector>

namespace {

using attendance::AttendanceQueue;
using attendance::Event;
using attendance::QueueStatus;

using attendance_test::FileFlash;
using attendance_test::require;

std::vector<Event> read_events(AttendanceQueue &queue)
{
    std::vector<Event> events;
    std::size_t cursor = 0;
    Event event;
    QueueStatus status;
    while ((status = queue.next(cursor, event)) == QueueStatus::ok) {
        events.push_back(event);
    }
    require(status == QueueStatus::end, "read committed events");
    return events;
}

void check_interval_and_reboot(const std::filesystem::path &image)
{
    Event saved{};
    {
        FileFlash flash(image, 256);
        AttendanceQueue queue(flash, 7);
        require(read_events(queue).empty(), "fresh 1 MiB partition is empty");
        require(queue.append(0, 1000, saved) == QueueStatus::invalid, "reject undefined member key");
        require(queue.append(101, 1000, saved) == QueueStatus::ok && saved.sequence == 0, "record first check-in");
        require(queue.append(102, 2000, saved) == QueueStatus::ok, "accept a different member immediately");
        require(queue.append(101, 30999, saved) == QueueStatus::repeated, "reject same member at 29,999 ms");
        require(queue.append(101, 31000, saved) == QueueStatus::ok && saved.sequence == 2, "accept at 30,000 ms");
        require(queue.append(103, 30500, saved) == QueueStatus::invalid, "reject backwards uptime within a boot");
    }
    {
        FileFlash flash(image, 256, false);
        AttendanceQueue same_boot(flash, 7, 5000);
        const auto events = read_events(same_boot);
        require(events.size() == 3 && events[0].member_key == 101 && events[1].member_key == 102
                && events[2].uptime_ms == 31000 && events[2].sequence == 2, "reopen preserves events in order");
        require(same_boot.append(101, 35999, saved) == QueueStatus::repeated, "restore configurable interval");
        require(same_boot.append(101, 36000, saved) == QueueStatus::ok && saved.sequence == 3, "continue sequence");
    }
    {
        FileFlash flash(image, 256, false);
        AttendanceQueue new_boot(flash, 8);
        require(new_boot.append(101, 50, saved) == QueueStatus::ok && saved.boot_id == 8
                && saved.sequence == 0, "new boot begins its own monotonic clock and sequence");
        const auto events = read_events(new_boot);
        require(events.size() == 5 && events[0].boot_id == 7
                && events[4].boot_id == 8 && events[4].uptime_ms == 50, "older events survive a reboot");
    }
}

void check_torn_write(const std::filesystem::path &image, int write_number, std::size_t bytes)
{
    Event saved{};
    {
        FileFlash flash(image, 1);
        AttendanceQueue queue(flash, 9);
        require(queue.append(101, 100, saved) == QueueStatus::ok, "commit first event before interruption");
        flash.interrupt_program(write_number, bytes);
        require(queue.append(102, 200, saved) == QueueStatus::io_error && saved.member_key == 101,
                "an interrupted write cannot report success or produce a saved event");
    }
    {
        FileFlash flash(image, 1, false);
        AttendanceQueue recovery(flash, 9);
        require(read_events(recovery).size() == 1, "ignore the partially programmed slot after restart");
        require(recovery.append(102, 200, saved) == QueueStatus::ok && saved.sequence == 1,
                "retry retains a usable slot and does not suppress the failed event");
        const auto events = read_events(recovery);
        require(events.size() == 2 && events[0].member_key == 101
                && events[1].member_key == 102, "earlier event and retried event survive together");
    }
}

void check_uncertain_commit(const std::filesystem::path &image)
{
    FileFlash flash(image, 1);
    AttendanceQueue queue(flash, 10);
    Event saved{};
    flash.interrupt_program(1, 16);
    require(queue.append(101, 100, saved) == QueueStatus::io_error, "report uncertain commit as an error");
    require(queue.append(101, 100, saved) == QueueStatus::repeated, "rescan a committed marker before retry");
    require(queue.append(102, 200, saved) == QueueStatus::ok && saved.sequence == 1, "sequence stays unique");
    require(read_events(queue).size() == 2, "uncertain commit is stored once");
}

void check_full_and_sector_boundary(const std::filesystem::path &image)
{
    constexpr std::uint32_t slots = 170;
    {
        FileFlash flash(image, 2);
        AttendanceQueue queue(flash, 11);
        Event saved{};
        for (std::uint32_t index = 0; index < slots; ++index) {
            require(queue.append(index + 1, index, saved) == QueueStatus::ok, "append across sectors");
        }
        require(queue.append(1000, slots, saved) == QueueStatus::full, "refuse when the queue is full");
    }
    FileFlash flash(image, 2, false);
    AttendanceQueue queue(flash, 12);
    const auto events = read_events(queue);
    require(events.size() == slots, "full image retains its records after a restart");
    for (std::uint32_t index = 0; index < slots; ++index) {
        require(events[index].member_key == index + 1 && events[index].sequence == index
                && events[index].boot_id == 11, "full queue did not overwrite entries");
    }
}

void check_corruption(const std::filesystem::path &image)
{
    FileFlash flash(image, 1);
    Event saved{};
    AttendanceQueue queue(flash, 13);
    require(queue.append(101, 100, saved) == QueueStatus::ok, "write a record before corruption");
    flash.corrupt(4);
    AttendanceQueue reopened(flash, 14);
    std::size_t cursor = 0;
    require(reopened.next(cursor, saved) == QueueStatus::corrupt, "detect damaged committed record");
    require(reopened.append(102, 200, saved) == QueueStatus::corrupt, "keep damaged image for recovery");
}

} // namespace

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "supply a directory for the simulated flash images");
        const std::filesystem::path directory(argv[1]);
        std::filesystem::create_directories(directory);
        check_interval_and_reboot(directory / "reboot.bin");
        std::cout << "PASS per-member interval, exact 30-second boundary, reboot and sequence\n";
        check_torn_write(directory / "torn-payload.bin", 0, 8);
        check_torn_write(directory / "torn-marker.bin", 1, 2);
        std::cout << "PASS interrupted payload and interrupted commit marker\n";
        check_uncertain_commit(directory / "uncertain-commit.bin");
        std::cout << "PASS retry after a committed write reported a storage error\n";
        check_full_and_sector_boundary(directory / "full.bin");
        std::cout << "PASS sector boundary, full queue and preservation of older events\n";
        check_corruption(directory / "corrupt.bin");
        std::cout << "PASS checksum verification of committed records\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
