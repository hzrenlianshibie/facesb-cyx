#include "attendance_upload.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <utility>

#include "cJSON.h"

namespace attendance {
namespace {

constexpr std::size_t max_batch = 100;

using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
using JsonText = std::unique_ptr<char, decltype(&cJSON_free)>;

bool is_digit(char character)
{
    return character >= '0' && character <= '9';
}

bool valid_identifier(const std::string &value)
{
    return !value.empty() && value.find('\0') == std::string::npos;
}

bool add_time(cJSON *record, const EventTime &time)
{
    if (time.state == TimeState::untrusted) {
        return cJSON_AddStringToObject(record, "time_state", "untrusted") != nullptr;
    }
    const auto occurred_at = format_occurred_at(time.utc_ms);
    const auto *state_name = time.state == TimeState::synced ? "synced" : "backfilled";
    return !occurred_at.empty() && cJSON_AddStringToObject(record, "time_state", state_name)
           && cJSON_AddStringToObject(record, "occurred_at", occurred_at.c_str());
}

bool add_event(cJSON *events, const Event &event, const std::string &event_id,
               const std::string &device_id, const std::string &user_id, const EventTime &time)
{
    Json record(cJSON_CreateObject(), cJSON_Delete);
    if (!record || !cJSON_AddStringToObject(record.get(), "event_id", event_id.c_str())
        || !cJSON_AddStringToObject(record.get(), "device_id", device_id.c_str())
        || !cJSON_AddStringToObject(record.get(), "user_id", user_id.c_str())
        || !cJSON_AddRawToObject(record.get(), "uptime_ms", std::to_string(event.uptime_ms).c_str())
        || !add_time(record.get(), time)
        || !cJSON_AddStringToObject(record.get(), "type", "attendance")
        || !cJSON_AddItemToArray(events, record.get())) {
        return false;
    }
    record.release();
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

std::string_view string_field(const cJSON *object, std::string_view name)
{
    const cJSON *field = unique_field(object, name);
    return cJSON_IsString(field) ? std::string_view(field->valuestring) : std::string_view{};
}

std::optional<ReceiptStatus> read_receipt_status(std::string_view status)
{
    if (status == "accepted") {
        return ReceiptStatus::accepted;
    }
    if (status == "duplicate") {
        return ReceiptStatus::duplicate;
    }
    if (status == "rejected") {
        return ReceiptStatus::rejected;
    }
    return std::nullopt;
}

bool readable_json_text(std::string_view body)
{
    if (body.find('\0') != std::string_view::npos) {
        return false;
    }
    // cJSON strings are NUL-terminated. Reject escapes that could truncate a parsed value.
    for (auto slash = body.find('\\'); slash != std::string_view::npos; slash = body.find('\\', slash + 2)) {
        if (slash + 1 == body.size()) {
            return false;
        }
        if (body[slash + 1] == 'u') {
            const auto digits = body.substr(slash + 2, 4);
            const bool valid_hex = std::all_of(digits.begin(), digits.end(), [](char digit) {
                return is_digit(digit) || (digit >= 'a' && digit <= 'f') || (digit >= 'A' && digit <= 'F');
            });
            if (digits.size() != 4 || digits == "0000" || !valid_hex) {
                return false;
            }
        }
    }
    return true;
}

std::optional<std::int64_t> positive_int_field(const cJSON *object, std::string_view name)
{
    const cJSON *field = unique_field(object, name);
    if (!cJSON_IsNumber(field) || !std::isfinite(field->valuedouble)) {
        return std::nullopt;
    }
    const double raw = field->valuedouble;
    if (raw < 1.0 || raw > 9007199254740991.0 || std::floor(raw) != raw) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(raw);
}

bool parse_command_array(const cJSON *commands_json, std::vector<DeviceCommand> &out)
{
    if (!cJSON_IsArray(commands_json)) {
        return false;
    }
    out.clear();
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, commands_json) {
        if (!cJSON_IsObject(item)) {
            return false;
        }
        const auto command_id = positive_int_field(item, "command_id");
        const auto device_id = string_field(item, "device_id");
        const auto user_id = string_field(item, "user_id");
        const auto type = string_field(item, "type");
        if (!command_id || device_id.empty() || user_id.empty() || type.empty()) {
            return false;
        }
        out.push_back({*command_id, std::string(device_id), std::string(user_id), std::string(type)});
    }
    return true;
}

std::optional<UploadDelivery> read_delivery(const std::string &body, const std::vector<std::string> &ids,
                                            std::size_t next_cursor)
{
    if (!readable_json_text(body)) {
        return std::nullopt;
    }
    Json document(cJSON_ParseWithLengthOpts(body.c_str(), body.size() + 1, nullptr, true), cJSON_Delete);
    if (!cJSON_IsObject(document.get())) {
        return std::nullopt;
    }
    const auto server_time = parse_server_time(string_field(document.get(), "server_time"));
    const auto *receipts = unique_field(document.get(), "receipts");
    if (!server_time || !cJSON_IsArray(receipts) || cJSON_GetArraySize(receipts) != static_cast<int>(ids.size())) {
        return std::nullopt;
    }

    UploadDelivery delivery{next_cursor, *server_time, {}};
    delivery.receipts.reserve(ids.size());
    const cJSON *item = nullptr;
    cJSON_ArrayForEach(item, receipts) {
        if (!cJSON_IsObject(item)) {
            return std::nullopt;
        }
        const auto event_id = string_field(item, "event_id");
        const auto status = read_receipt_status(string_field(item, "status"));
        const auto reason = string_field(item, "reason");
        const bool repeated_id = std::any_of(delivery.receipts.begin(), delivery.receipts.end(),
            [event_id](const UploadReceipt &receipt) { return receipt.event_id == event_id; });
        if (!status || std::find(ids.begin(), ids.end(), event_id) == ids.end() || repeated_id
            || (*status == ReceiptStatus::rejected && reason.empty())) {
            return std::nullopt;
        }
        delivery.receipts.push_back({std::string(event_id), *status, std::string(reason)});
    }
    if (const auto *commands_field = unique_field(document.get(), "commands")) {
        if (!parse_command_array(commands_field, delivery.commands)) {
            return std::nullopt;
        }
    }
    if (const auto interval = positive_int_field(document.get(), "heartbeat_interval_s")) {
        if (*interval <= static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
            delivery.heartbeat_interval_s = static_cast<std::uint32_t>(*interval);
        }
    }
    return delivery;
}

} // namespace

std::optional<std::vector<DeviceCommand>> parse_commands_json(
    std::string_view body, std::optional<std::int64_t> *out_server_time_ms,
    int *out_voice_volume, int *out_cooldown_seconds)
{
    if (out_server_time_ms) {
        out_server_time_ms->reset();
    }
    if (out_voice_volume) {
        *out_voice_volume = -1;
    }
    if (out_cooldown_seconds) {
        *out_cooldown_seconds = -1;
    }
    if (!readable_json_text(body)) {
        return std::nullopt;
    }
    std::string owned(body.begin(), body.end());
    Json document(cJSON_ParseWithLengthOpts(owned.c_str(), owned.size() + 1, nullptr, true), cJSON_Delete);
    if (!cJSON_IsObject(document.get())) {
        return std::nullopt;
    }
    if (out_server_time_ms) {
        if (const auto *time_field = unique_field(document.get(), "server_time")) {
            if (!cJSON_IsString(time_field) || !time_field->valuestring) {
                return std::nullopt;
            }
            const auto parsed_ms = parse_server_time(time_field->valuestring);
            if (!parsed_ms) {
                return std::nullopt;
            }
            *out_server_time_ms = *parsed_ms;
        }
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
    const auto *commands_field = unique_field(document.get(), "commands");
    std::vector<DeviceCommand> parsed;
    if (!commands_field || !parse_command_array(commands_field, parsed)) {
        return std::nullopt;
    }
    return parsed;
}

UploadStatus status_for(PreparePost outcome)
{
    switch (outcome) {
    case PreparePost::idle: return UploadStatus::idle;
    case PreparePost::invalid_input: return UploadStatus::invalid_input;
    case PreparePost::queue_error: return UploadStatus::queue_error;
    case PreparePost::clock_error: return UploadStatus::clock_error;
    case PreparePost::encoding_error:
    case PreparePost::ready: return UploadStatus::encoding_error;
    }
    return UploadStatus::encoding_error;
}

PreparedPost prepare_post(AttendanceQueue &queue, std::size_t cursor, const std::string &device_id,
                          UploadServices &services, std::size_t batch_limit, const AttendanceClock *clock)
{
    PreparedPost prepared;
    if (!valid_identifier(device_id) || batch_limit == 0 || batch_limit > max_batch) {
        prepared.outcome = PreparePost::invalid_input;
        return prepared;
    }
    Json request(cJSON_CreateObject(), cJSON_Delete);
    auto *events = request ? cJSON_AddArrayToObject(request.get(), "events") : nullptr;
    if (!events) {
        prepared.outcome = PreparePost::encoding_error;
        return prepared;
    }

    prepared.batch.next_cursor = cursor;
    for (std::size_t index = 0; index < batch_limit; ++index) {
        Event event;
        const auto status = queue.next(prepared.batch.next_cursor, event);
        if (status == QueueStatus::end) {
            break;
        }
        if (status != QueueStatus::ok) {
            prepared.outcome = PreparePost::queue_error;
            return prepared;
        }
        const auto member_id = services.member_id(event.member_key);
        if (!valid_identifier(member_id)) {
            prepared.outcome = PreparePost::invalid_input;
            return prepared;
        }
        EventTime time;
        if (clock && !clock->event_time(event, time)) {
            prepared.outcome = PreparePost::clock_error;
            return prepared;
        }
        auto event_id = device_id + "-" + std::to_string(event.boot_id) + "-" + std::to_string(event.sequence);
        if (!add_event(events, event, event_id, device_id, member_id, time)) {
            prepared.outcome = PreparePost::encoding_error;
            return prepared;
        }
        prepared.batch.event_ids.push_back(std::move(event_id));
    }
    if (prepared.batch.event_ids.empty()) {
        prepared.outcome = PreparePost::idle;
        return prepared;
    }

    JsonText payload(cJSON_PrintUnformatted(request.get()), cJSON_free);
    if (!payload) {
        prepared.outcome = PreparePost::encoding_error;
        return prepared;
    }
    prepared.batch.body = payload.get();
    prepared.outcome = PreparePost::ready;
    return prepared;
}

UploadStatus accept_post(const PendingBatch &batch, const UploadResponse &response, UploadServices &services,
                         std::size_t &cursor)
{
    if (response.status_code == 0) {
        return UploadStatus::no_reply;
    }
    if (response.status_code != 200) {
        return UploadStatus::http_error;
    }
    const auto delivery = read_delivery(response.body, batch.event_ids, batch.next_cursor);
    if (!delivery) {
        return UploadStatus::invalid_reply;
    }
    if (!services.store_delivery(*delivery)) {
        return UploadStatus::checkpoint_error;
    }
    cursor = delivery->next_cursor;
    return UploadStatus::progressed;
}

UploadStatus upload_pending(AttendanceQueue &queue, std::size_t &cursor, const std::string &device_id,
                            UploadServices &services, std::size_t batch_limit, const AttendanceClock *clock)
{
    const auto prepared = prepare_post(queue, cursor, device_id, services, batch_limit, clock);
    if (prepared.outcome != PreparePost::ready) {
        return status_for(prepared.outcome);
    }
    const auto response = services.post_events(upload_events_path, prepared.batch.body);
    return accept_post(prepared.batch, response, services, cursor);
}

} // namespace attendance
