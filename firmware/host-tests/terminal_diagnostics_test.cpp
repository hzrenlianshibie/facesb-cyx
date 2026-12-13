#include "terminal_diagnostics.hpp"
#include "file_flash.hpp"

#include <iostream>
#include <string_view>

namespace {
using namespace attendance;
using namespace attendance_test;

class Reclaim final : public QueueReclaimStore {
public:
    bool read(QueueReclaimState &result) override { result = saved; return true; }
    bool write(const QueueReclaimState &value) override { saved = value; return true; }
    QueueReclaimState saved;
};

void check_snapshot(const std::filesystem::path &image)
{
    FileFlash flash(image, 2);
    Reclaim reclaim;
    AttendanceQueue queue(flash, 12, 30000, &reclaim);
    QueueSnapshot value;
    Event event{};
    require(queue.inspect(0, value) == QueueStatus::ok && value.capacity_slots > 0
                && value.free_slots == value.capacity_slots && value.pending_events == 0, "empty queue diagnostic is valid");
    const auto capacity = value.capacity_slots;
    require(queue.append(1, 0, event) == QueueStatus::ok && queue.append(2, 400, event) == QueueStatus::ok,
            "two committed members");
    flash.interrupt_program(0, 8);
    require(queue.append(3, 800, event) == QueueStatus::io_error, "leave a torn slot");
    require(queue.inspect(1, value) == QueueStatus::ok && value.pending_events == 1 && value.retained_events == 2
                && value.occupied_slots == 3 && value.free_slots == capacity - 3,
            "torn writes consume capacity but are never counted as pending events");
    require(queue.append(3, 1200, event) == QueueStatus::ok && queue.inspect(3, value) == QueueStatus::ok
                && value.pending_events == 1, "a durable cursor beyond a torn slot counts only committed successors");
    require(queue.inspect(capacity + 1, value) == QueueStatus::invalid && value.capacity_slots == 0,
            "invalid checkpoints never display misleading empty or healthy capacity");
    for (std::size_t i = 4; i < capacity; ++i) {
        require(queue.append(static_cast<std::uint32_t>(100 + i), 40000 + i, event) == QueueStatus::ok,
                "fill diagnostic fixture");
    }
    require(queue.inspect(0, value) == QueueStatus::ok && value.free_slots == 0
                && value.pending_events == capacity - 1 && flash.erase_calls == 0,
            "a full queue inspection preserves all undelivered records");
    require(queue.reclaim_confirmed(capacity / 2, 80000) == QueueStatus::ok
                && queue.inspect(capacity / 2, value) == QueueStatus::ok
                && value.free_slots == capacity / 2 && value.pending_events == capacity / 2
                && flash.erase_calls == 1, "capacity and pending counts remain correct after safe sector reclamation");
    require(queue.inspect(0, value) == QueueStatus::invalid, "a checkpoint behind the reclaimed head fails closed");
    flash.corrupt(AttendanceQueue::sector_size);
    require(queue.inspect(capacity / 2, value) == QueueStatus::corrupt && value.retained_events == 0,
            "corrupt storage is reported instead of publishing partial counts");
}

void check_recent_results()
{
    TerminalDiagnostics state;
    require(!state.check_in && !state.upload, "fresh boot has no fabricated success results");
    state.note_check_in({CheckInStatus::full, 7, std::nullopt}, 1000);
    require(state.check_in && state.check_in->status == CheckInStatus::full && state.check_in->uptime_ms == 1000,
            "last check-in retains the actual failure and boot uptime");
    state.note_upload({UploadStatus::no_reply, false}, 2000);
    state.note_upload({UploadStatus::idle, false}, 3000);
    require(state.upload && state.upload->status == UploadStatus::no_reply && state.upload->uptime_ms == 2000,
            "empty polls cannot overwrite the last network error");
    state.note_upload({UploadStatus::progressed, true}, 4000);
    require(state.upload->status == UploadStatus::progressed && state.upload->clock_anchor_failed,
            "delivery success and a clock checkpoint failure remain distinguishable");
    state.note_upload({UploadStatus::progressed, false}, 5000);
    require(!state.upload->clock_anchor_failed, "a later valid upload reports current recovery");
    require(std::string_view(upload_status_name(UploadStatus::checkpoint_error)) == "checkpoint_error"
                && std::string_view(checkin_status_name(CheckInStatus::storage_error)) == "storage_error"
                && std::string_view(output_state_name(OutputState::queue_full)) == "queue_full",
            "diagnostic failure labels are readable");
}
} // namespace

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "expected a simulation flash file");
        check_snapshot(argv[1]);
        check_recent_results();
        std::cout << "PASS diagnostics for pending events, torn/full/corrupt storage, reclamation, and last real results\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
