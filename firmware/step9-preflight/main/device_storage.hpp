#pragma once

#include "attendance_members.hpp"
#include "attendance_upload.hpp"

#include "esp_partition.h"

namespace step9 {

inline constexpr auto demo_device_id = "SIM-91";
inline constexpr std::uint32_t demo_a = 1;
inline constexpr std::uint32_t demo_b = 2;
inline constexpr std::uint32_t demo_unknown = 99;

std::string_view demo_member_id(std::uint32_t member_key);

class EventPartition final : public attendance::QueueStorage {
public:
    EventPartition();
    std::size_t size() const override;
    bool read(std::size_t offset, void *data, std::size_t length) override;
    bool program(std::size_t offset, const void *data, std::size_t length) override;
    bool erase_sector(std::size_t offset) override;
    bool blank();

private:
    const esp_partition_t *const partition_;
};

enum class QueueOwner { serial_demo, camera_trial };

class PersistentState final : public attendance::QueueReclaimStore, public attendance::ClockAnchorStore,
                              public attendance::MemberRemovalStore {
public:
    explicit PersistentState(QueueOwner owner = QueueOwner::serial_demo);
    std::optional<std::uint32_t> begin_boot(EventPartition &partition);
    bool read_cursor(std::size_t &cursor) const;
    bool store_delivery(const attendance::UploadDelivery &delivery) const;

    bool read(attendance::QueueReclaimState &state) override;
    bool write(const attendance::QueueReclaimState &state) override;
    bool read(std::uint32_t boot_id, std::optional<attendance::ClockAnchor> &anchor) override;
    bool save(std::uint32_t boot_id, const attendance::ClockAnchor &anchor) override;
    attendance::MemberState member_state(std::uint32_t member_key) override;
    bool save_removal_state(std::uint32_t member_key, attendance::MemberState state) override;

private:
    const char *const state_namespace_;
    const char *const other_namespace_;
};

} // namespace step9
