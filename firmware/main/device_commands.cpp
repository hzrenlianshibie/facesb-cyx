#include "device_commands.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

#include "cJSON.h"

namespace attendance {
namespace {

constexpr std::uint8_t log_version = 1;
constexpr std::size_t log_header_size = 3;
constexpr std::size_t max_ack_reason_bytes = 200;

using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
using JsonText = std::unique_ptr<char, decltype(&cJSON_free)>;

void put_u16(std::vector<std::uint8_t> &bytes, std::uint16_t value)
{
    bytes.push_back(static_cast<std::uint8_t>(value & 0xffU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xffU));
}

std::uint16_t get_u16(const std::uint8_t *bytes)
{
    return static_cast<std::uint16_t>(bytes[0]) | static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[1]) << 8U);
}

void put_i64(std::vector<std::uint8_t> &bytes, std::int64_t value)
{
    const auto bits = static_cast<std::uint64_t>(value);
    for (unsigned shift = 0; shift < 64; shift += 8) {
        bytes.push_back(static_cast<std::uint8_t>((bits >> shift) & 0xffU));
    }
}

std::int64_t get_i64(const std::uint8_t *bytes)
{
    std::uint64_t bits = 0;
    for (unsigned i = 0; i < 8; ++i) {
        bits |= static_cast<std::uint64_t>(bytes[i]) << (i * 8U);
    }
    return static_cast<std::int64_t>(bits);
}

bool decode_log(const std::vector<std::uint8_t> &bytes, std::vector<std::int64_t> &entries)
{
    entries.clear();
    if (bytes.empty()) {
        return true;
    }
    if (bytes.size() < log_header_size || bytes.size() > CompletedCommandLog::max_encoded_bytes
        || bytes[0] != log_version) {
        return false;
    }
    const std::size_t count = get_u16(bytes.data() + 1);
    if (count > CompletedCommandLog::max_entries || bytes.size() != log_header_size + count * 8) {
        return false;
    }
    entries.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto id = get_i64(bytes.data() + log_header_size + i * 8);
        if (id <= 0 || std::find(entries.begin(), entries.end(), id) != entries.end()) {
            return false;
        }
        entries.push_back(id);
    }
    return true;
}

const cJSON *unique_field(const cJSON *object, std::string_view name)
{
    const cJSON *value = nullptr;
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, object) {
        if (item->string && name == item->string) {
            if (value) {
                return nullptr;
            }
            value = item;
        }
    }
    return value;
}

CommandOutcome send_ack(std::int64_t command_id, bool done, std::string_view reason, CommandTransport &transport,
                        CommandOutcome success_outcome)
{
    const auto payload = encode_command_ack(command_id, done, reason);
    if (payload.empty()) {
        return CommandOutcome::invalid_reply;
    }
    const auto response = transport.post_command_ack(device_command_ack_path, payload);
    if (response.status_code == 0) {
        return CommandOutcome::no_reply;
    }
    if (response.status_code == 401) {
        return CommandOutcome::unauthorized;
    }
    if (response.status_code != 200) {
        return CommandOutcome::http_error;
    }
    if (!parse_command_ack_reply(response.body, command_id, done)) {
        return CommandOutcome::invalid_reply;
    }
    return success_outcome;
}

} // namespace

bool CompletedCommandLog::open()
{
    std::vector<std::uint8_t> bytes;
    std::vector<std::int64_t> entries;
    healthy_ = storage_.read(bytes) && decode_log(bytes, entries);
    entries_ = healthy_ ? std::move(entries) : std::vector<std::int64_t>{};
    return healthy_;
}

bool CompletedCommandLog::contains(std::int64_t command_id) const
{
    if (!healthy_ || command_id <= 0) {
        return false;
    }
    return std::find(entries_.begin(), entries_.end(), command_id) != entries_.end();
}

bool CompletedCommandLog::publish(std::vector<std::int64_t> entries)
{
    std::vector<std::uint8_t> bytes;
    bytes.reserve(log_header_size + entries.size() * 8);
    bytes.push_back(log_version);
    put_u16(bytes, static_cast<std::uint16_t>(entries.size()));
    for (const auto id : entries) {
        put_i64(bytes, id);
    }
    if (!storage_.write(bytes)) {
        healthy_ = false;
        return false;
    }
    entries_ = std::move(entries);
    return true;
}

bool CompletedCommandLog::mark_completed(std::int64_t command_id)
{
    if (!healthy_ || command_id <= 0) {
        return false;
    }
    if (contains(command_id)) {
        return true;
    }
    auto updated = entries_;
    if (updated.size() >= max_entries) {
        updated.erase(updated.begin());
    }
    updated.push_back(command_id);
    return publish(std::move(updated));
}

std::string encode_command_ack(std::int64_t command_id, bool done, std::string_view reason)
{
    if (command_id <= 0) {
        return {};
    }
    Json object(cJSON_CreateObject(), cJSON_Delete);
    if (!object || !cJSON_AddRawToObject(object.get(), "command_id", std::to_string(command_id).c_str())
        || !cJSON_AddStringToObject(object.get(), "status", done ? "done" : "retry")) {
        return {};
    }
    if (!done && !reason.empty()) {
        std::string trimmed(reason.substr(0, max_ack_reason_bytes));
        if (!cJSON_AddStringToObject(object.get(), "reason", trimmed.c_str())) {
            return {};
        }
    }
    JsonText payload(cJSON_PrintUnformatted(object.get()), cJSON_free);
    return payload ? std::string(payload.get()) : std::string{};
}

bool parse_command_ack_reply(std::string_view body, std::int64_t expected_command_id, bool expected_done)
{
    if (body.empty() || body.find('\0') != std::string_view::npos || expected_command_id <= 0) {
        return false;
    }
    std::string owned(body.begin(), body.end());
    Json document(cJSON_ParseWithLengthOpts(owned.c_str(), owned.size() + 1, nullptr, true), cJSON_Delete);
    if (!cJSON_IsObject(document.get())) {
        return false;
    }
    const auto *id_field = unique_field(document.get(), "command_id");
    const auto *status_field = unique_field(document.get(), "status");
    if (!cJSON_IsNumber(id_field) || !std::isfinite(id_field->valuedouble)
        || std::floor(id_field->valuedouble) != id_field->valuedouble
        || static_cast<std::int64_t>(id_field->valuedouble) != expected_command_id
        || !cJSON_IsString(status_field)) {
        return false;
    }
    const std::string_view status(status_field->valuestring);
    // Server preserves done even if a delayed retry arrives; accept done in both cases.
    return expected_done ? (status == "done") : (status == "retry" || status == "done");
}

std::optional<std::vector<RosterEntryPayload>> parse_roster_json(std::string_view body, int *out_voice_volume,
                                                                 int *out_cooldown_seconds)
{
    if (out_voice_volume) {
        *out_voice_volume = -1;
    }
    if (out_cooldown_seconds) {
        *out_cooldown_seconds = -1;
    }
    if (body.empty() || body.find('\0') != std::string_view::npos) {
        return std::nullopt;
    }
    std::string owned(body.begin(), body.end());
    Json document(cJSON_ParseWithLengthOpts(owned.c_str(), owned.size() + 1, nullptr, true), cJSON_Delete);
    if (!cJSON_IsObject(document.get())) {
        return std::nullopt;
    }
    if (out_voice_volume) {
        const auto *vol_field = unique_field(document.get(), "voice_volume");
        if (cJSON_IsNumber(vol_field) && std::isfinite(vol_field->valuedouble)
            && std::floor(vol_field->valuedouble) == vol_field->valuedouble
            && vol_field->valuedouble >= 0.0 && vol_field->valuedouble <= 100.0) {
            *out_voice_volume = static_cast<int>(vol_field->valuedouble);
        }
    }
    if (out_cooldown_seconds) {
        const auto *cd_field = unique_field(document.get(), "cooldown_seconds");
        if (cJSON_IsNumber(cd_field) && std::isfinite(cd_field->valuedouble)
            && std::floor(cd_field->valuedouble) == cd_field->valuedouble
            && cd_field->valuedouble >= 1.0 && cd_field->valuedouble <= 3600.0) {
            *out_cooldown_seconds = static_cast<int>(cd_field->valuedouble);
        }
    }
    const auto *members = unique_field(document.get(), "members");
    if (!cJSON_IsArray(members)) {
        return std::nullopt;
    }
    std::vector<RosterEntryPayload> out;
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, members) {
        if (!cJSON_IsObject(item)) {
            return std::nullopt;
        }
        const auto *id_field = unique_field(item, "user_id");
        const auto *name_field = unique_field(item, "name");
        const auto *spoken_field = unique_field(item, "spoken_name");
        if (!cJSON_IsString(id_field) || !id_field->valuestring || !id_field->valuestring[0]) {
            return std::nullopt;
        }
        std::string_view spoken;
        if (cJSON_IsString(spoken_field) && spoken_field->valuestring && spoken_field->valuestring[0]) {
            spoken = spoken_field->valuestring;
        } else if (cJSON_IsString(name_field) && name_field->valuestring && name_field->valuestring[0]) {
            spoken = name_field->valuestring;
        } else {
            continue;
        }
        out.push_back({id_field->valuestring, std::string(spoken)});
    }
    return out;
}

bool send_command_ack(std::int64_t command_id, bool done, std::string_view reason, CommandTransport &transport,
                      bool &unauthorized)
{
    unauthorized = false;
    const auto outcome = send_ack(command_id, done, reason, transport, CommandOutcome::done);
    unauthorized = (outcome == CommandOutcome::unauthorized);
    return outcome == CommandOutcome::done;
}

CommandOutcome process_device_command(const DeviceCommand &command, std::string_view expected_device_id,
                                      CompletedCommandLog &log, MemberCommandTarget &target,
                                      CommandTransport &transport)
{
    if (command.command_id <= 0 || expected_device_id.empty() || command.user_id.empty()) {
        return CommandOutcome::ignored;
    }
    if (command.device_id != expected_device_id) {
        return CommandOutcome::ignored;
    }
    const bool is_delete = (command.type == "delete_member");
    const bool is_photo_enroll = (command.type == "enroll_photo");
    const bool is_photo_angle = (command.type == "enroll_photo_angle");
    if (!is_delete && !is_photo_enroll && !is_photo_angle) {
        return send_ack(command.command_id, false, "unsupported_command_type", transport, CommandOutcome::retried);
    }
    if (!log.healthy()) {
        (void)send_ack(command.command_id, false, "command_log_unhealthy", transport, CommandOutcome::retried);
        return CommandOutcome::storage_error;
    }
    if (log.contains(command.command_id)) {
        // Already completed previously: never touch a potentially re-enrolled/updated member.
        return send_ack(command.command_id, true, {}, transport, CommandOutcome::already_completed);
    }

    if (is_photo_enroll || is_photo_angle) {
        const auto key = target.find_member_key_by_user_id(command.user_id);
        if (!key) {
            return send_ack(command.command_id, false, "member_not_in_roster", transport, CommandOutcome::retried);
        }
        if (!target.queue_remote_photo_enroll(command.command_id, *key, is_photo_angle)) {
            return send_ack(command.command_id, false, "enroll_busy_or_unsupported", transport, CommandOutcome::retried);
        }
        return CommandOutcome::deferred;
    }

    if (const auto key = target.find_member_key_by_user_id(command.user_id)) {
        const auto removal = target.remove_member_by_key(*key);
        if (removal == MemberRemoval::disable_failed) {
            return send_ack(command.command_id, false, "local_disable_failed", transport, CommandOutcome::retried);
        }
        if (removal == MemberRemoval::retry_required) {
            return send_ack(command.command_id, false, "face_erase_retry_required", transport, CommandOutcome::retried);
        }
    }

    if (!log.mark_completed(command.command_id)) {
        (void)send_ack(command.command_id, false, "command_log_storage_error", transport, CommandOutcome::retried);
        return CommandOutcome::storage_error;
    }
    return send_ack(command.command_id, true, {}, transport, CommandOutcome::done);
}

CommandPollResult process_device_commands(const std::vector<DeviceCommand> &commands,
                                          std::string_view expected_device_id, CompletedCommandLog &log,
                                          MemberCommandTarget &target, CommandTransport &transport)
{
    CommandPollResult summary;
    summary.ok = true;
    summary.received = commands.size();
    for (const auto &cmd : commands) {
        const auto outcome = process_device_command(cmd, expected_device_id, log, target, transport);
        switch (outcome) {
        case CommandOutcome::done:
            ++summary.completed;
            break;
        case CommandOutcome::already_completed:
            ++summary.already_completed;
            break;
        case CommandOutcome::deferred:
            ++summary.deferred;
            break;
        case CommandOutcome::retried:
            ++summary.retried;
            break;
        case CommandOutcome::ignored:
            break;
        case CommandOutcome::unauthorized:
            summary.ok = false;
            summary.unauthorized = true;
            ++summary.failed;
            return summary;
        case CommandOutcome::no_reply:
            summary.ok = false;
            summary.transport_error = true;
            ++summary.failed;
            return summary;
        case CommandOutcome::storage_error:
        case CommandOutcome::http_error:
        case CommandOutcome::invalid_reply:
            summary.ok = false;
            ++summary.failed;
            break;
        }
    }
    return summary;
}

CommandPollResult poll_device_commands(std::string_view expected_device_id, CompletedCommandLog &log,
                                       MemberCommandTarget &target, CommandTransport &transport,
                                       AttendanceClock *clock, std::uint64_t fallback_uptime_ms)
{
    CommandPollResult summary;
    const auto response = transport.get_commands(device_commands_path);
    if (response.status_code == 0) {
        summary.transport_error = true;
        return summary;
    }
    if (response.status_code == 401) {
        summary.unauthorized = true;
        return summary;
    }
    if (response.status_code != 200) {
        return summary;
    }
    std::optional<std::int64_t> server_time_ms;
    const auto parsed = parse_commands_json(response.body, &server_time_ms);
    if (!parsed) {
        return summary;
    }
    bool clock_synchronized = false;
    if (clock && server_time_ms) {
        std::uint64_t sample_ms = fallback_uptime_ms;
        if (response.finished_uptime_ms >= response.started_uptime_ms && response.finished_uptime_ms != 0) {
            sample_ms = response.started_uptime_ms + (response.finished_uptime_ms - response.started_uptime_ms) / 2;
        }
        clock_synchronized = clock->synchronize(sample_ms, *server_time_ms);
    }
    summary = process_device_commands(*parsed, expected_device_id, log, target, transport);
    summary.clock_synchronized = clock_synchronized;
    return summary;
}

} // namespace attendance
