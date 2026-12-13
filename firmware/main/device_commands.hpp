#pragma once

#include "attendance_members.hpp"
#include "attendance_upload.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace attendance {

inline constexpr std::string_view device_commands_path = "/api/v1/device/commands";
inline constexpr std::string_view device_command_ack_path = "/api/v1/device/commands/ack";
inline constexpr std::string_view device_roster_path = "/api/v1/device/roster";
inline constexpr std::string_view device_enroll_photo_prefix = "/api/v1/device/enroll-photo/";

class CommandHistoryStorage {
public:
    virtual ~CommandHistoryStorage() = default;
    // An empty, successful read represents an uninitialized command log.
    virtual bool read(std::vector<std::uint8_t> &bytes) = 0;
    virtual bool write(const std::vector<std::uint8_t> &bytes) = 0;
};

class CompletedCommandLog {
public:
    static constexpr std::size_t max_entries = 256;
    static constexpr std::size_t max_encoded_bytes = 3 + max_entries * 8;

    explicit CompletedCommandLog(CommandHistoryStorage &storage) : storage_(storage) {}
    bool open();
    bool healthy() const { return healthy_; }
    bool contains(std::int64_t command_id) const;
    bool mark_completed(std::int64_t command_id);
    const std::vector<std::int64_t> &entries() const { return entries_; }

private:
    bool publish(std::vector<std::int64_t> entries);

    CommandHistoryStorage &storage_;
    std::vector<std::int64_t> entries_;
    bool healthy_ = false;
};

class CommandTransport {
public:
    virtual ~CommandTransport() = default;
    virtual UploadResponse get_commands(std::string_view path) = 0;
    virtual UploadResponse post_command_ack(std::string_view path, std::string_view body) = 0;
};

class MemberCommandTarget {
public:
    virtual ~MemberCommandTarget() = default;
    virtual std::optional<std::uint32_t> find_member_key_by_user_id(std::string_view user_id) const = 0;
    virtual MemberRemoval remove_member_by_key(std::uint32_t member_key) = 0;
    virtual bool queue_remote_photo_enroll(std::int64_t, std::uint32_t, bool = false) { return false; }
};

enum class CommandOutcome {
    done,
    already_completed,
    deferred,
    retried,
    ignored,
    storage_error,
    no_reply,
    unauthorized,
    http_error,
    invalid_reply,
};

struct CommandPollResult {
    bool ok = false;
    bool unauthorized = false;
    bool transport_error = false;
    bool clock_synchronized = false;
    std::size_t received = 0;
    std::size_t completed = 0;
    std::size_t already_completed = 0;
    std::size_t deferred = 0;
    std::size_t retried = 0;
    std::size_t failed = 0;
};

struct RosterEntryPayload {
    std::string user_id;
    std::string spoken_name;
};

std::optional<std::vector<RosterEntryPayload>> parse_roster_json(std::string_view body,
                                                                 int *out_voice_volume = nullptr,
                                                                 int *out_cooldown_seconds = nullptr);

std::string encode_command_ack(std::int64_t command_id, bool done, std::string_view reason = {});
bool parse_command_ack_reply(std::string_view body, std::int64_t expected_command_id, bool expected_done);
bool send_command_ack(std::int64_t command_id, bool done, std::string_view reason, CommandTransport &transport,
                      bool &unauthorized);

CommandOutcome process_device_command(const DeviceCommand &command, std::string_view expected_device_id,
                                      CompletedCommandLog &log, MemberCommandTarget &target,
                                      CommandTransport &transport);

CommandPollResult process_device_commands(const std::vector<DeviceCommand> &commands,
                                          std::string_view expected_device_id, CompletedCommandLog &log,
                                          MemberCommandTarget &target, CommandTransport &transport);

CommandPollResult poll_device_commands(std::string_view expected_device_id, CompletedCommandLog &log,
                                       MemberCommandTarget &target, CommandTransport &transport,
                                       AttendanceClock *clock = nullptr, std::uint64_t fallback_uptime_ms = 0);

} // namespace attendance
