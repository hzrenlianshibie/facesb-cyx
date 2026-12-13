#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace attendance {

// Erased bytes are 0xff. A successful program call has written all bytes to storage.
class QueueStorage {
public:
    virtual ~QueueStorage() = default;
    virtual std::size_t size() const = 0;
    virtual bool read(std::size_t offset, void *data, std::size_t length) = 0;
    virtual bool program(std::size_t offset, const void *data, std::size_t length) = 0;
    virtual bool erase_sector(std::size_t) { return false; }
};

struct QueueReclaimState {
    std::size_t first_slot = 0;
    bool erase_pending = false;
};

class QueueReclaimStore {
public:
    virtual ~QueueReclaimStore() = default;
    // Read durable state. The zero state is valid for a new or append-only queue.
    virtual bool read(QueueReclaimState &state) = 0;
    // Publish the entire state atomically. A failed result may still have committed.
    virtual bool write(const QueueReclaimState &state) = 0;
};

struct Event {
    // Stable device-local key. The roster maps it to the MyOrgNiz member ID.
    std::uint32_t member_key;
    std::uint32_t boot_id;
    std::uint32_t sequence;
    std::uint64_t uptime_ms;
};

enum class QueueStatus { ok, repeated, full, invalid, io_error, corrupt, end };

struct QueueSnapshot {
    std::size_t capacity_slots = 0;
    std::size_t occupied_slots = 0; // Includes interrupted, uncommitted writes.
    std::size_t free_slots = 0;
    std::size_t retained_events = 0;
    std::size_t pending_events = 0; // Committed events after the durable delivery cursor.
};

// One owner calls this queue serially. uptime_ms is monotonic within a boot.
class AttendanceQueue {
public:
    static constexpr std::size_t sector_size = 4096;
    static constexpr std::uint64_t default_interval_ms = 30000;

    AttendanceQueue(QueueStorage &storage, std::uint32_t boot_id,
                    std::uint64_t interval_ms = default_interval_ms,
                    QueueReclaimStore *reclaim_store = nullptr);

    // Acknowledge a new check-in only when this returns ok.
    QueueStatus append(std::uint32_t member_key, std::uint64_t uptime_ms, Event &saved);

    // Use the saved upload cursor, or zero for a new queue. Cursors do not wrap with flash offsets.
    QueueStatus next(std::size_t &cursor, Event &event);

    // On-demand diagnostics. Does not advance delivery or reclaim a confirmed sector.
    // Normal recovery of an already-persisted erase intent still applies.
    QueueStatus inspect(std::size_t delivery_cursor, QueueSnapshot &snapshot);

    std::uint64_t interval_ms() const { return interval_ms_; }
    void set_interval_ms(std::uint64_t interval_ms) { interval_ms_ = interval_ms; }

    // Reclaim at most one sector using a cursor persisted together with receipt outcomes and rejection reasons.
    QueueStatus reclaim_confirmed(std::size_t cursor, std::uint64_t uptime_ms);

private:
    enum class Slot { erased, incomplete, committed };

    QueueStatus restore();
    QueueStatus read_slot(std::size_t index, Slot &slot, Event &event);
    QueueStatus check_interval(std::uint32_t member_key, std::uint64_t uptime_ms);
    QueueStatus can_reclaim_first_sector(std::uint64_t uptime_ms, bool &allowed);
    bool finish_erase(QueueReclaimState &state);
    std::size_t capacity() const;

    QueueStorage &storage_;
    const std::uint32_t boot_id_;
    std::uint64_t interval_ms_;
    QueueReclaimStore *const reclaim_store_;
    std::size_t head_ = 0;
    std::size_t tail_ = 0;
    std::optional<Event> last_event_;
    std::size_t last_event_slot_ = 0;
    bool ready_ = false;
};

} // namespace attendance
