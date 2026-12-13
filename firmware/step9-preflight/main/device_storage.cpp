#include "device_storage.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cinttypes>
#include <cstdio>
#include <limits>

#include "esp_log.h"
#include "esp_random.h"
#include "nvs.h"
#include "nvs_flash.h"

namespace step9 {
namespace {

constexpr auto tag = "offline-state";
constexpr auto serial_namespace = "step9_demo";
constexpr auto camera_namespace = "att_cam_trial";
constexpr std::size_t expected_partition_size = 1024 * 1024;
constexpr std::uint8_t removal_pending_value = 1;
constexpr std::uint8_t removed_value = 2;

class Nvs {
public:
    Nvs(const char *space, nvs_open_mode_t mode) : error_(nvs_open(space, mode, &handle_)) {}
    ~Nvs()
    {
        if (error_ == ESP_OK) {
            nvs_close(handle_);
        }
    }

    Nvs(const Nvs &) = delete;
    Nvs &operator=(const Nvs &) = delete;
    bool valid() const { return error_ == ESP_OK; }
    esp_err_t error() const { return error_; }
    nvs_handle_t handle() const { return handle_; }

private:
    nvs_handle_t handle_ = 0;
    const esp_err_t error_;
};

bool read_u64(nvs_handle_t handle, const char *key, std::uint64_t &value)
{
    value = 0;
    const auto result = nvs_get_u64(handle, key, &value);
    return result == ESP_OK || result == ESP_ERR_NVS_NOT_FOUND;
}

bool write_u64(nvs_handle_t handle, const char *key, std::uint64_t value)
{
    return nvs_set_u64(handle, key, value) == ESP_OK && nvs_commit(handle) == ESP_OK;
}

std::array<char, 10> numbered_key(char prefix, std::uint32_t number)
{
    std::array<char, 10> key{};
    std::snprintf(key.data(), key.size(), "%c%08" PRIx32, prefix, number);
    return key;
}

bool parse_number(std::string_view text, std::uint32_t &value)
{
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end;
}

std::optional<std::array<char, 15>> rejection_key(std::string_view id)
{
    constexpr std::string_view prefix = "SIM-91-";
    if (id.substr(0, prefix.size()) != prefix) {
        return std::nullopt;
    }
    id.remove_prefix(prefix.size());
    const auto separator = id.find('-');
    std::uint32_t boot_id;
    std::uint32_t sequence;
    if (separator == std::string_view::npos || !parse_number(id.substr(0, separator), boot_id)
        || !parse_number(id.substr(separator + 1), sequence)) {
        return std::nullopt;
    }

    constexpr auto digits = "0123456789abcdefghijklmnopqrstuv";
    std::uint64_t identity = (static_cast<std::uint64_t>(boot_id) << 32) | sequence;
    std::array<char, 15> key{};
    key[0] = 'r';
    for (std::size_t index = key.size() - 2; index > 0; --index) {
        key[index] = digits[identity & 31];
        identity >>= 5;
    }
    return key;
}

bool store_rejection(nvs_handle_t handle, const attendance::UploadReceipt &receipt)
{
    const auto key = rejection_key(receipt.event_id);
    if (!key) {
        return false;
    }
    std::size_t length = 0;
    const auto result = nvs_get_str(handle, key->data(), nullptr, &length);
    if (result == ESP_OK) {
        return true;
    }
    const auto value = receipt.event_id + " " + receipt.reason;
    return result == ESP_ERR_NVS_NOT_FOUND && nvs_set_str(handle, key->data(), value.c_str()) == ESP_OK;
}

} // namespace

PersistentState::PersistentState(QueueOwner owner)
    : state_namespace_(owner == QueueOwner::serial_demo ? serial_namespace : camera_namespace),
      other_namespace_(owner == QueueOwner::serial_demo ? camera_namespace : serial_namespace)
{
}

std::string_view demo_member_id(std::uint32_t member_key)
{
    switch (member_key) {
    case demo_a: return "DEMO-01";
    case demo_b: return "DEMO-02";
    case demo_unknown: return "DEMO-UNKNOWN";
    default: return {};
    }
}

attendance::MemberState PersistentState::member_state(std::uint32_t member_key)
{
    using attendance::MemberState;
    if (demo_member_id(member_key).empty()) {
        return MemberState::unknown;
    }
    Nvs store(state_namespace_, NVS_READONLY);
    if (!store.valid()) {
        return MemberState::storage_error;
    }
    const auto key = numbered_key('d', member_key);
    std::uint8_t value = 0;
    const auto result = nvs_get_u8(store.handle(), key.data(), &value);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return MemberState::active;
    }
    if (result == ESP_OK && value == removal_pending_value) {
        return MemberState::removal_pending;
    }
    if (result == ESP_OK && value == removed_value) {
        return MemberState::removed;
    }
    return MemberState::storage_error;
}

bool PersistentState::save_removal_state(std::uint32_t member_key, attendance::MemberState state)
{
    using attendance::MemberState;
    if (demo_member_id(member_key).empty() || (state != MemberState::removal_pending && state != MemberState::removed)) {
        return false;
    }
    Nvs store(state_namespace_, NVS_READWRITE);
    const auto key = numbered_key('d', member_key);
    const auto value = state == MemberState::removal_pending ? removal_pending_value : removed_value;
    return store.valid() && nvs_set_u8(store.handle(), key.data(), value) == ESP_OK && nvs_commit(store.handle()) == ESP_OK;
}

EventPartition::EventPartition()
    : partition_(esp_partition_find_first(ESP_PARTITION_TYPE_DATA, static_cast<esp_partition_subtype_t>(0x41), "evtq"))
{
}

std::size_t EventPartition::size() const
{
    return partition_ && partition_->size == expected_partition_size ? partition_->size : 0;
}

bool EventPartition::read(std::size_t offset, void *data, std::size_t length)
{
    return size() && esp_partition_read(partition_, offset, data, length) == ESP_OK;
}

bool EventPartition::program(std::size_t offset, const void *data, std::size_t length)
{
    return size() && esp_partition_write(partition_, offset, data, length) == ESP_OK;
}

bool EventPartition::erase_sector(std::size_t offset)
{
    return size() && esp_partition_erase_range(partition_, offset, attendance::AttendanceQueue::sector_size) == ESP_OK;
}

bool EventPartition::blank()
{
    std::array<std::uint8_t, 512> bytes;
    if (!size()) {
        return false;
    }
    for (std::size_t offset = 0; offset < size(); offset += bytes.size()) {
        if (!read(offset, bytes.data(), bytes.size())
            || !std::all_of(bytes.begin(), bytes.end(), [](auto byte) { return byte == 0xff; })) {
            return false;
        }
    }
    return true;
}

std::optional<std::uint32_t> PersistentState::begin_boot(EventPartition &partition)
{
    const auto init = nvs_flash_init();
    if (init != ESP_OK || !partition.size()) {
        ESP_LOGE(tag, "STEP9 STORAGE_INIT_FAILED nvs=%s evtq=%zu", esp_err_to_name(init), partition.size());
        return std::nullopt;
    }

    const Nvs other(other_namespace_, NVS_READONLY);
    std::uint32_t other_boot = 0;
    const auto other_owner = other.valid() ? nvs_get_u32(other.handle(), "last_boot", &other_boot) : other.error();
    if (other_owner != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(tag, "EVTQ_OWNER_CONFLICT alternate attendance mode owns the queue or could not be checked");
        return std::nullopt;
    }

    const Nvs store(state_namespace_, NVS_READWRITE);
    if (!store.valid()) {
        return std::nullopt;
    }
    std::uint32_t previous = 0;
    const auto result = nvs_get_u32(store.handle(), "last_boot", &previous);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        if (!partition.blank()) {
            ESP_LOGE(tag, "STEP9 EVTQ_NOT_BLANK existing records have no preflight state");
            return std::nullopt;
        }
        previous = esp_random() & 0x7fffffffU;
    } else if (result != ESP_OK || previous == std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
    }

    const auto boot_id = previous + 1;
    if (nvs_set_u32(store.handle(), "last_boot", boot_id) != ESP_OK || nvs_commit(store.handle()) != ESP_OK) {
        return std::nullopt;
    }
    return boot_id;
}

bool PersistentState::read_cursor(std::size_t &cursor) const
{
    const Nvs store(state_namespace_, NVS_READONLY);
    std::uint64_t value;
    if (!store.valid() || !read_u64(store.handle(), "cursor", value)
        || value > std::numeric_limits<std::size_t>::max()) {
        return false;
    }
    cursor = static_cast<std::size_t>(value);
    return true;
}

bool PersistentState::store_delivery(const attendance::UploadDelivery &delivery) const
{
    const Nvs store(state_namespace_, NVS_READWRITE);
    std::uint64_t current;
    if (!store.valid() || !read_u64(store.handle(), "cursor", current) || delivery.next_cursor < current) {
        return false;
    }
    bool has_rejections = false;
    for (const auto &receipt : delivery.receipts) {
        if (receipt.status == attendance::ReceiptStatus::rejected) {
            if (!store_rejection(store.handle(), receipt)) {
                return false;
            }
            has_rejections = true;
        }
    }
    // A reset between these two commits causes a harmless retry, with its rejection already recorded.
    if (has_rejections && nvs_commit(store.handle()) != ESP_OK) {
        return false;
    }
    return write_u64(store.handle(), "cursor", delivery.next_cursor);
}

bool PersistentState::read(attendance::QueueReclaimState &state)
{
    const Nvs store(state_namespace_, NVS_READONLY);
    std::uint64_t value;
    if (!store.valid() || !read_u64(store.handle(), "erase_state", value)
        || (value >> 1) > std::numeric_limits<std::size_t>::max()) {
        return false;
    }
    state = {static_cast<std::size_t>(value >> 1), (value & 1) != 0};
    return true;
}

bool PersistentState::write(const attendance::QueueReclaimState &state)
{
    const Nvs store(state_namespace_, NVS_READWRITE);
    static_assert(std::numeric_limits<std::size_t>::digits < std::numeric_limits<std::uint64_t>::digits);
    const auto value = (static_cast<std::uint64_t>(state.first_slot) << 1) | state.erase_pending;
    return store.valid() && write_u64(store.handle(), "erase_state", value);
}

bool PersistentState::read(std::uint32_t boot_id, std::optional<attendance::ClockAnchor> &anchor)
{
    anchor.reset();
    const Nvs store(state_namespace_, NVS_READONLY);
    if (!store.valid()) {
        return false;
    }
    const auto key = numbered_key('t', boot_id);
    std::array<std::uint64_t, 2> values;
    std::size_t length = sizeof(values);
    const auto result = nvs_get_blob(store.handle(), key.data(), values.data(), &length);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        return true;
    }
    if (result != ESP_OK || length != sizeof(values) || values[1] > std::numeric_limits<std::int64_t>::max()) {
        return false;
    }
    anchor = attendance::ClockAnchor{values[0], static_cast<std::int64_t>(values[1])};
    return true;
}

bool PersistentState::save(std::uint32_t boot_id, const attendance::ClockAnchor &anchor)
{
    const Nvs store(state_namespace_, NVS_READWRITE);
    const auto key = numbered_key('t', boot_id);
    const std::array<std::uint64_t, 2> values{anchor.uptime_ms, static_cast<std::uint64_t>(anchor.utc_ms)};
    return store.valid() && nvs_set_blob(store.handle(), key.data(), values.data(), sizeof(values)) == ESP_OK
           && nvs_commit(store.handle()) == ESP_OK;
}

} // namespace step9
