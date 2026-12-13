#include "attendance_queue.hpp"

#include <algorithm>
#include <array>
#include <limits>

namespace attendance {
namespace {

constexpr std::uint8_t erased = 0xff;
constexpr std::uint32_t format = 0x31515645; // EVQ1 in little-endian order.
constexpr std::uint32_t committed = 0x51444e45;
constexpr std::size_t crc_offset = 24;
constexpr std::size_t payload_size = 32;
constexpr std::size_t marker_size = 16;
constexpr std::size_t slot_size = payload_size + marker_size;
constexpr std::size_t slots_per_sector = AttendanceQueue::sector_size / slot_size;

std::size_t slot_offset(std::size_t index)
{
    return (index / slots_per_sector) * AttendanceQueue::sector_size
           + (index % slots_per_sector) * slot_size;
}

template <typename UInt>
void encode(std::uint8_t *data, UInt value)
{
    for (std::size_t byte = 0; byte < sizeof(UInt); ++byte) {
        data[byte] = static_cast<std::uint8_t>(value >> (byte * 8));
    }
}

template <typename UInt>
UInt decode(const std::uint8_t *data)
{
    UInt value = 0;
    for (std::size_t byte = 0; byte < sizeof(UInt); ++byte) {
        value |= static_cast<UInt>(data[byte]) << (byte * 8);
    }
    return value;
}

std::uint32_t checksum(const std::uint8_t *data, std::size_t length)
{
    std::uint32_t crc = 0xffffffff;
    for (std::size_t byte = 0; byte < length; ++byte) {
        crc ^= data[byte];
        for (int bit = 0; bit < 8; ++bit) {
            const bool low_bit = (crc & 1) != 0;
            crc >>= 1;
            if (low_bit) {
                crc ^= 0xedb88320;
            }
        }
    }
    return ~crc;
}

constexpr auto max_uptime_ms = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

} // namespace

AttendanceQueue::AttendanceQueue(QueueStorage &storage, std::uint32_t boot_id,
                                 std::uint64_t interval_ms, QueueReclaimStore *reclaim_store)
    : storage_(storage), boot_id_(boot_id), interval_ms_(interval_ms), reclaim_store_(reclaim_store)
{
}

std::size_t AttendanceQueue::capacity() const
{
    return storage_.size() / sector_size * slots_per_sector;
}

QueueStatus AttendanceQueue::read_slot(std::size_t index, Slot &slot, Event &event)
{
    std::array<std::uint8_t, slot_size> bytes{};
    if (!storage_.read(slot_offset(index % capacity()), bytes.data(), bytes.size())) {
        ready_ = false;
        return QueueStatus::io_error;
    }

    const auto *data = bytes.data();
    if (decode<std::uint32_t>(data + payload_size) != committed) {
        const bool blank = std::all_of(bytes.begin(), bytes.end(), [](auto byte) { return byte == erased; });
        slot = blank ? Slot::erased : Slot::incomplete;
        return QueueStatus::ok;
    }

    if (decode<std::uint32_t>(data) != format
        || decode<std::uint32_t>(data + crc_offset) != checksum(data, crc_offset)) {
        ready_ = false;
        return QueueStatus::corrupt;
    }

    event = {decode<std::uint32_t>(data + 4), decode<std::uint32_t>(data + 8),
             decode<std::uint32_t>(data + 12), decode<std::uint64_t>(data + 16)};
    slot = Slot::committed;
    return QueueStatus::ok;
}

QueueStatus AttendanceQueue::restore()
{
    if (ready_) {
        return QueueStatus::ok;
    }
    if (storage_.size() == 0 || storage_.size() % sector_size != 0) {
        return QueueStatus::invalid;
    }

    if (reclaim_store_) {
        QueueReclaimState state;
        if (!reclaim_store_->read(state)) {
            return QueueStatus::io_error;
        }
        const auto max_head = std::numeric_limits<std::size_t>::max() - capacity();
        if (state.first_slot % slots_per_sector != 0 || state.first_slot > max_head
            || (state.erase_pending && (capacity() <= slots_per_sector
                || slots_per_sector > max_head - state.first_slot))) {
            return QueueStatus::corrupt;
        }
        if (state.erase_pending && !finish_erase(state)) {
            return QueueStatus::io_error;
        }
        head_ = state.first_slot;
    }

    tail_ = head_;
    last_event_.reset();
    for (; tail_ - head_ < capacity(); ++tail_) {
        Slot slot;
        Event event;
        const auto status = read_slot(tail_, slot, event);
        if (status != QueueStatus::ok) {
            return status;
        }
        if (slot == Slot::erased) {
            break;
        }
        if (slot == Slot::committed) {
            last_event_ = event;
            last_event_slot_ = tail_;
        }
    }
    ready_ = true;
    return QueueStatus::ok;
}

QueueStatus AttendanceQueue::check_interval(std::uint32_t member_key, std::uint64_t uptime_ms)
{
    for (std::size_t index = tail_; index > head_; --index) {
        Slot slot;
        Event event;
        const auto status = read_slot(index - 1, slot, event);
        if (status != QueueStatus::ok) {
            return status;
        }
        if (slot != Slot::committed) {
            continue;
        }
        if (event.boot_id != boot_id_ || uptime_ms - event.uptime_ms >= interval_ms_) {
            break;
        }
        if (event.member_key == member_key) {
            return QueueStatus::repeated;
        }
    }
    return QueueStatus::ok;
}

QueueStatus AttendanceQueue::append(std::uint32_t member_key, std::uint64_t uptime_ms, Event &saved)
{
    if (member_key == 0 || uptime_ms > max_uptime_ms) {
        return QueueStatus::invalid;
    }
    const auto status = restore();
    if (status != QueueStatus::ok) {
        return status;
    }

    std::uint32_t sequence = 0;
    if (last_event_ && last_event_->boot_id == boot_id_) {
        if (uptime_ms < last_event_->uptime_ms) {
            return QueueStatus::invalid;
        }
        if (uptime_ms - last_event_->uptime_ms < interval_ms_) {
            const auto interval_status = check_interval(member_key, uptime_ms);
            if (interval_status != QueueStatus::ok) {
                return interval_status;
            }
        }
        if (last_event_->sequence == std::numeric_limits<std::uint32_t>::max()) {
            return QueueStatus::full;
        }
        sequence = last_event_->sequence + 1;
    }
    if (tail_ - head_ == capacity()) {
        return QueueStatus::full;
    }

    std::array<std::uint8_t, payload_size> payload;
    payload.fill(erased);
    encode(payload.data(), format);
    encode(payload.data() + 4, member_key);
    encode(payload.data() + 8, boot_id_);
    encode(payload.data() + 12, sequence);
    encode(payload.data() + 16, uptime_ms);
    encode(payload.data() + crc_offset, checksum(payload.data(), crc_offset));

    std::array<std::uint8_t, marker_size> marker;
    marker.fill(erased);
    encode(marker.data(), committed);
    const auto offset = slot_offset(tail_ % capacity());
    if (!storage_.program(offset, payload.data(), payload.size())
        || !storage_.program(offset + payload_size, marker.data(), marker.size())) {
        // Rescan before retrying. A reported write failure may have programmed some bytes.
        ready_ = false;
        return QueueStatus::io_error;
    }

    saved = {member_key, boot_id_, sequence, uptime_ms};
    last_event_ = saved;
    last_event_slot_ = tail_;
    ++tail_;
    return QueueStatus::ok;
}

QueueStatus AttendanceQueue::next(std::size_t &cursor, Event &event)
{
    const auto status = restore();
    if (status != QueueStatus::ok) {
        return status;
    }
    if (cursor < head_ || cursor > tail_) {
        return QueueStatus::invalid;
    }
    while (cursor < tail_) {
        Slot slot;
        const auto read_status = read_slot(cursor, slot, event);
        if (read_status != QueueStatus::ok) {
            return read_status;
        }
        ++cursor;
        if (slot == Slot::committed) {
            return QueueStatus::ok;
        }
    }
    return QueueStatus::end;
}

QueueStatus AttendanceQueue::inspect(std::size_t delivery_cursor, QueueSnapshot &snapshot)
{
    snapshot = {};
    const auto status = restore();
    if (status != QueueStatus::ok) return status;
    if (delivery_cursor < head_ || delivery_cursor > tail_) return QueueStatus::invalid;
    QueueSnapshot value;
    value.capacity_slots = capacity();
    value.occupied_slots = tail_ - head_;
    value.free_slots = value.capacity_slots - value.occupied_slots;
    for (std::size_t index = head_; index < tail_; ++index) {
        Slot slot;
        Event event;
        const auto result = read_slot(index, slot, event);
        if (result != QueueStatus::ok) return result;
        if (slot == Slot::committed) {
            ++value.retained_events;
            value.pending_events += index >= delivery_cursor;
        }
    }
    snapshot = value;
    return QueueStatus::ok;
}

QueueStatus AttendanceQueue::can_reclaim_first_sector(std::uint64_t uptime_ms, bool &allowed)
{
    const auto sector_end = head_ + slots_per_sector;
    // Retain the latest committed record, even if the following sector has only torn writes.
    allowed = !last_event_ || last_event_slot_ >= sector_end;
    if (!allowed || interval_ms_ == 0) {
        return QueueStatus::ok;
    }

    for (std::size_t index = sector_end; index > head_; --index) {
        Slot slot;
        Event event;
        const auto status = read_slot(index - 1, slot, event);
        if (status != QueueStatus::ok) {
            return status;
        }
        if (slot == Slot::committed) {
            // Keep any record the active boot still needs for its check-in interval.
            allowed = event.boot_id != boot_id_ || (uptime_ms >= event.uptime_ms
                      && uptime_ms - event.uptime_ms >= interval_ms_);
            break;
        }
    }
    return QueueStatus::ok;
}

bool AttendanceQueue::finish_erase(QueueReclaimState &state)
{
    if (!storage_.erase_sector(slot_offset(state.first_slot % capacity()))) {
        return false;
    }
    state.first_slot += slots_per_sector;
    state.erase_pending = false;
    return reclaim_store_->write(state);
}

QueueStatus AttendanceQueue::reclaim_confirmed(std::size_t cursor, std::uint64_t uptime_ms)
{
    if (!reclaim_store_) {
        return QueueStatus::ok;
    }
    const auto status = restore();
    if (status != QueueStatus::ok) {
        return status;
    }
    if (cursor < head_ || cursor > tail_ || uptime_ms > max_uptime_ms) {
        return QueueStatus::invalid;
    }
    if (cursor - head_ < slots_per_sector || tail_ - head_ <= slots_per_sector) {
        return QueueStatus::ok;
    }

    bool allowed;
    const auto check = can_reclaim_first_sector(uptime_ms, allowed);
    if (check != QueueStatus::ok || !allowed) {
        return check;
    }
    const auto max_head = std::numeric_limits<std::size_t>::max() - capacity();
    if (slots_per_sector > max_head - head_) {
        return QueueStatus::invalid;
    }

    QueueReclaimState state{head_, true};
    if (!reclaim_store_->write(state) || !finish_erase(state)) {
        // Recover the durable intent before looking at slots which may be partially erased.
        ready_ = false;
        return QueueStatus::io_error;
    }
    head_ = state.first_slot;
    return QueueStatus::ok;
}

} // namespace attendance
