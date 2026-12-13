#include "file_flash.hpp"
#include "file_queue_reclaim.hpp"

#include <chrono>
#include <iostream>

namespace {

using namespace attendance;
using attendance_test::FileFlash;
using attendance_test::FileQueueReclaim;
using attendance_test::require;

constexpr std::size_t sector_slots = 85;

void fill(AttendanceQueue &queue, std::uint32_t count)
{
    Event event;
    for (std::uint32_t index = 0; index < count; ++index) {
        require(queue.append(index + 1, index, event) == QueueStatus::ok, "fill queue with distinct events");
    }
}

void require_wrap_and_cooldown(const std::filesystem::path &directory)
{
    const auto image = directory / "wrap.bin";
    const auto state_path = directory / "wrap.state";
    {
        FileFlash flash(image, 2);
        FileQueueReclaim store(state_path);
        AttendanceQueue queue(flash, 7, 30000, &store);
        fill(queue, sector_slots * 2);
        Event saved;
        require(queue.append(900, 200, saved) == QueueStatus::full, "full queue refuses to overwrite existing records");
        require(queue.reclaim_confirmed(sector_slots - 1, 60000) == QueueStatus::ok && flash.erase_calls == 0,
                "a sector with an unconfirmed record is preserved");
        require(queue.reclaim_confirmed(sector_slots * 2 + 1, 60000) == QueueStatus::invalid && flash.erase_calls == 0,
                "an impossible cursor cannot erase a sector");
        require(queue.reclaim_confirmed(sector_slots, 30083) == QueueStatus::ok && flash.erase_calls == 0,
                "preserve acknowledged records that are still inside the check-in interval");
        require(queue.append(sector_slots, 30083, saved) == QueueStatus::repeated,
                "cooldown still finds previously uploaded records");
        require(queue.reclaim_confirmed(sector_slots, 30084) == QueueStatus::ok && flash.erase_calls == 1,
                "erase one fully handled sector at the cooldown boundary");
        std::size_t invalid_cursor = 0;
        require(queue.next(invalid_cursor, saved) == QueueStatus::invalid, "a stale cursor cannot silently skip data");
        require(queue.append(900, 30085, saved) == QueueStatus::ok && saved.sequence == sector_slots * 2,
                "wrap into erased storage without resetting the event sequence");
    }

    FileFlash flash(image, 2, false);
    FileQueueReclaim store(state_path);
    AttendanceQueue queue(flash, 7, 30000, &store);
    std::size_t cursor = sector_slots;
    Event event;
    for (std::size_t sequence = sector_slots; sequence <= sector_slots * 2; ++sequence) {
        require(queue.next(cursor, event) == QueueStatus::ok && event.sequence == sequence,
                "restart reads original and wrapped events in append order");
    }
    require(queue.next(cursor, event) == QueueStatus::end, "end cursor is stable after a wrap");
    require(queue.append(901, 30086, event) == QueueStatus::ok && event.sequence == sector_slots * 2 + 1,
            "restart preserves the latest sequence");
}

void require_interrupted_erase(const std::filesystem::path &directory, const char *name,
                              FileQueueReclaim::Failure failure, bool partial_erase)
{
    const auto image = directory / (std::string(name) + ".bin");
    const auto state_path = directory / (std::string(name) + ".state");
    {
        FileFlash flash(image, 2);
        FileQueueReclaim store(state_path);
        AttendanceQueue queue(flash, 9, 0, &store);
        fill(queue, sector_slots + 1);
        store.next_failure = failure;
        if (partial_erase) {
            flash.interrupt_erase(113);
        }
        require(queue.reclaim_confirmed(sector_slots, 1000) == QueueStatus::io_error,
                "interrupted reclaim reports a storage error");
        require(flash.erase_calls == (failure == FileQueueReclaim::Failure::intent_write ? 0U : 1U),
                "a failed intent write never starts erasing");
    }

    FileFlash flash(image, 2, false);
    FileQueueReclaim store(state_path);
    AttendanceQueue queue(flash, 10, 0, &store);
    std::size_t cursor = sector_slots;
    Event event;
    require(queue.next(cursor, event) == QueueStatus::ok && event.member_key == sector_slots + 1
                && event.boot_id == 9, "recovery never erases the next pending sector");
    require(queue.next(cursor, event) == QueueStatus::end, "pending sector contains exactly one event");
    QueueReclaimState state;
    require(store.read(state) && !state.erase_pending, "no unfinished erase remains after recovery");
    const bool should_resume = partial_erase || failure == FileQueueReclaim::Failure::final_write;
    require(flash.erase_calls == (should_resume ? 1U : 0U), "resume only an erase with durable intent");
    if (failure == FileQueueReclaim::Failure::intent_write) {
        std::size_t old_cursor = 0;
        require(state.first_slot == 0 && queue.next(old_cursor, event) == QueueStatus::ok && event.member_key == 1,
                "initial event remains readable when no erase intent was stored");
    } else {
        require(state.first_slot == sector_slots, "persist new head after recovery");
    }
}

void require_last_committed_survives(const std::filesystem::path &directory)
{
    FileFlash flash(directory / "last.bin", 2);
    FileQueueReclaim store(directory / "last.state");
    AttendanceQueue queue(flash, 11, 0, &store);
    fill(queue, sector_slots);
    Event event;
    flash.interrupt_program(0, 7);
    require(queue.append(900, 1000, event) == QueueStatus::io_error, "interrupt the first write of the next sector");
    require(queue.reclaim_confirmed(sector_slots, 1000) == QueueStatus::ok && flash.erase_calls == 0,
            "a torn slot is not a replacement for the latest committed record");
    require(queue.append(900, 1001, event) == QueueStatus::ok && event.sequence == sector_slots,
            "next event keeps its original sequence after the torn write");
    require(queue.reclaim_confirmed(sector_slots, 1001) == QueueStatus::ok && flash.erase_calls == 1,
            "old sector becomes eligible once a later event has committed");
}

void require_bounded_erase(const std::filesystem::path &directory)
{
    FileFlash flash(directory / "bounded.bin", 3);
    FileQueueReclaim store(directory / "bounded.state");
    AttendanceQueue queue(flash, 12, 0, &store);
    fill(queue, sector_slots * 2 + 1);
    const auto delivered = sector_slots * 2;
    require(queue.reclaim_confirmed(delivered, 1000) == QueueStatus::ok && flash.erase_calls == 1,
            "one poll erases at most one confirmed sector");
    require(queue.reclaim_confirmed(delivered, 1001) == QueueStatus::ok && flash.erase_calls == 2,
            "the next poll can clear another fully confirmed sector");
    Event event;
    std::size_t cursor = delivered;
    require(queue.next(cursor, event) == QueueStatus::ok && event.sequence == delivered,
            "bounded reclaim preserves the first pending event");
}

} // namespace

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "supply a directory for simulated flash");
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto directory = std::filesystem::path(argv[1]) / std::to_string(nonce);
        std::filesystem::create_directories(directory);
        require_wrap_and_cooldown(directory);
        require_interrupted_erase(directory, "intent", FileQueueReclaim::Failure::intent_write, false);
        require_interrupted_erase(directory, "partial", FileQueueReclaim::Failure::none, true);
        require_interrupted_erase(directory, "finalize", FileQueueReclaim::Failure::final_write, false);
        require_interrupted_erase(directory, "result", FileQueueReclaim::Failure::final_result, false);
        require_last_committed_survives(directory);
        require_bounded_erase(directory);
        std::cout << "PASS confirmed-sector recycling, wraparound and reboot, interrupted erases, and cooldown retention\n";
    } catch (const std::exception &error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
