#include "attendance_demo.hpp"
#include "attendance_terminal.hpp"
#include "device_link.hpp"
#include "device_storage.hpp"

#include <cinttypes>
#include <cstring>

#include "esp_console.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

namespace {

using namespace attendance;

constexpr auto tag = "offline-preflight";
constexpr std::uint32_t face_a = 701;
constexpr std::uint32_t face_b = 702;
constexpr std::uint32_t face_unknown_on_server = 799;

std::uint64_t uptime()
{
    return static_cast<std::uint64_t>(esp_timer_get_time()) / 1000;
}

const char *receipt_label(ReceiptStatus status)
{
    switch (status) {
    case ReceiptStatus::accepted: return "accepted";
    case ReceiptStatus::duplicate: return "duplicate";
    case ReceiptStatus::rejected: return "rejected";
    }
    return "unknown";
}

class PreflightUpload final : public UploadProgressServices {
public:
    explicit PreflightUpload(step9::PersistentState &state) : state_(state) {}

    std::string member_id(std::uint32_t member_key) override
    {
        return std::string(step9::demo_member_id(member_key));
    }

    UploadResponse post_events(std::string_view path, std::string_view body) override
    {
        return step9::post_demo_events(path, body);
    }

    bool store_delivery(const UploadDelivery &delivery) override
    {
        if (!state_.store_delivery(delivery)) {
            ESP_LOGE(tag, "STEP9 CHECKPOINT_FAILED cursor=%zu", delivery.next_cursor);
            return false;
        }
        for (const auto &receipt : delivery.receipts) {
            ESP_LOGI(tag, "STEP9 RECEIPT event=%s status=%s reason=%s", receipt.event_id.c_str(),
                     receipt_label(receipt.status), receipt.reason.c_str());
        }
        ESP_LOGI(tag, "STEP9 CHECKPOINT cursor=%zu", delivery.next_cursor);
        return true;
    }

    bool read_cursor(std::size_t &cursor) override { return state_.read_cursor(cursor); }
    std::uint64_t uptime_ms() const override { return uptime(); }

private:
    step9::PersistentState &state_;
};

class DemoFaceLookup final : public FaceMemberLookup {
public:
    std::optional<std::uint32_t> member_key(std::uint32_t face_id) const override
    {
        switch (face_id) {
        case face_a: return step9::demo_a;
        case face_b: return step9::demo_b;
        case face_unknown_on_server: return step9::demo_unknown;
        default: return std::nullopt;
        }
    }
};

enum class Command { status, offline, online, sample_a, sample_b, sample_unmapped, sample_unknown, remove_b };

constexpr struct {
    const char *name;
    const char *help;
    Command command;
} command_table[] {
    {"step9-status", "Show the stored upload cursor and next pending event", Command::status},
    {"step9-offline", "Stop test Wi-Fi", Command::offline},
    {"step9-online", "Start test Wi-Fi and resume upload", Command::online},
    {"step9-a", "Queue a simulated check-in for DEMO-01", Command::sample_a},
    {"step9-b", "Queue a simulated check-in for DEMO-02", Command::sample_b},
    {"step9-unmapped", "Submit a face ID with no member mapping", Command::sample_unmapped},
    {"step9-unknown", "Queue a simulated check-in for rejection testing", Command::sample_unknown},
    {"step9-remove-b", "Persistently disable DEMO-02 and simulate face removal", Command::remove_b},
};

QueueHandle_t commands = nullptr;

int enqueue_command(int argc, char **argv)
{
    if (argc != 1) {
        return 1;
    }
    for (const auto &entry : command_table) {
        if (std::strcmp(entry.name, argv[0]) == 0) {
            return xQueueSend(commands, &entry.command, 0) == pdTRUE ? 0 : 1;
        }
    }
    return 1;
}

bool start_console()
{
    commands = xQueueCreate(8, sizeof(Command));
    if (!commands) {
        return false;
    }
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "offline-test>";
    esp_console_dev_uart_config_t uart_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    esp_console_repl_t *repl = nullptr;
    if (esp_console_new_repl_uart(&uart_config, &repl_config, &repl) != ESP_OK) {
        return false;
    }
    for (const auto &entry : command_table) {
        esp_console_cmd_t command{};
        command.command = entry.name;
        command.help = entry.help;
        command.func = enqueue_command;
        if (esp_console_cmd_register(&command) != ESP_OK) {
            return false;
        }
    }
    return esp_console_start_repl(repl) == ESP_OK;
}

void print_status(step9::TestStation &station, step9::PersistentState &state, AttendanceQueue &queue)
{
    std::size_t cursor;
    if (!state.read_cursor(cursor)) {
        ESP_LOGE(tag, "STEP9 CURSOR_READ_FAILED");
        return;
    }
    auto next = cursor;
    Event event;
    const auto status = queue.next(next, event);
    if (status == QueueStatus::ok) {
        ESP_LOGI(tag, "STEP9 STATUS online=%d cursor=%zu next=%s-%" PRIu32 "-%" PRIu32,
                 station.online(), cursor, step9::demo_device_id, event.boot_id, event.sequence);
    } else if (status == QueueStatus::end) {
        ESP_LOGI(tag, "STEP9 STATUS online=%d cursor=%zu pending=0", station.online(), cursor);
    } else {
        ESP_LOGE(tag, "STEP9 QUEUE_READ_FAILED cursor=%zu status=%d", cursor, static_cast<int>(status));
    }
}

class SerialCheckInFeedback final : public CheckInFeedback {
public:
    void notify(const CheckInNotice &notice) override
    {
        switch (notice.status) {
        case CheckInStatus::recorded:
            ESP_LOGI(tag, "STEP9 QUEUED event=%s-%" PRIu32 "-%" PRIu32 " member=%" PRIu32,
                     step9::demo_device_id, notice.event->boot_id, notice.event->sequence, notice.member_key);
            break;
        case CheckInStatus::repeated:
            ESP_LOGI(tag, "STEP9 REPEATED member=%" PRIu32, notice.member_key);
            break;
        case CheckInStatus::full: ESP_LOGW(tag, "STEP9 QUEUE_FULL"); break;
        case CheckInStatus::invalid_input: ESP_LOGW(tag, "STEP9 INVALID_CHECKIN"); break;
        case CheckInStatus::storage_error: ESP_LOGE(tag, "STEP9 STORAGE_ERROR"); break;
        case CheckInStatus::unrecognized: ESP_LOGI(tag, "STEP9 UNRECOGNIZED"); break;
        case CheckInStatus::member_disabled: ESP_LOGI(tag, "STEP9 MEMBER_DISABLED member=%" PRIu32, notice.member_key); break;
        case CheckInStatus::ignored: break;
        }
    }
};

class DemoFaceStore final : public MemberFaceStore {
public:
    bool erase_member_face(std::uint32_t member_key) override { return member_key == step9::demo_b; }
};

void remove_demo_b(AttendanceTerminal &terminal)
{
    switch (terminal.remove(step9::demo_b)) {
    case MemberRemoval::removed: ESP_LOGI(tag, "STEP9 DEMO_FACE_REMOVED member=DEMO-02"); break;
    case MemberRemoval::retry_required: ESP_LOGW(tag, "STEP9 REMOVAL_PENDING member=DEMO-02"); break;
    case MemberRemoval::disable_failed: ESP_LOGE(tag, "STEP9 DISABLE_FAILED member=DEMO-02"); break;
    case MemberRemoval::unknown: ESP_LOGW(tag, "STEP9 UNKNOWN_REMOVAL_MEMBER"); break;
    }
}

void run_command(Command command, step9::TestStation &station, step9::PersistentState &state,
                 AttendanceQueue &queue, AttendanceTerminal &terminal)
{
    switch (command) {
    case Command::status: print_status(station, state, queue); break;
    case Command::offline: station.set_online(false); break;
    case Command::online: station.set_online(true); break;
    case Command::sample_a: terminal.check_in({RecognitionStatus::matched, face_a}, uptime()); break;
    case Command::sample_b: terminal.check_in({RecognitionStatus::matched, face_b}, uptime()); break;
    case Command::sample_unmapped:
        terminal.check_in({RecognitionStatus::matched, step9::demo_a}, uptime());
        break;
    case Command::sample_unknown:
        terminal.check_in({RecognitionStatus::matched, face_unknown_on_server}, uptime());
        break;
    case Command::remove_b: remove_demo_b(terminal); break;
    }
}

} // namespace

void step9::run_attendance_demo()
{
    step9::EventPartition partition;
    step9::PersistentState state;
    const auto boot_id = state.begin_boot(partition);
    if (!boot_id || !start_console()) {
        ESP_LOGE(tag, "STEP9 PREFLIGHT_INIT_FAILED");
        return;
    }

    AttendanceQueue queue(partition, *boot_id, AttendanceQueue::default_interval_ms, &state);
    AttendanceClock clock(state, *boot_id);
    PreflightUpload services(state);
    step9::TestStation station;
    SerialCheckInFeedback feedback;
    DemoFaceLookup lookup;
    DemoFaceStore faces;
    AttendanceTerminal terminal(queue, state, lookup, faces, feedback, step9::demo_device_id, services, clock);
    ESP_LOGI(tag, "STEP9 READY boot=%" PRIu32 " offline=1 demo=1", *boot_id);
    if (state.member_state(step9::demo_b) == MemberState::removal_pending) {
        remove_demo_b(terminal);
    }
    print_status(station, state, queue);

    for (;;) {
        Command command;
        if (xQueueReceive(commands, &command, pdMS_TO_TICKS(100)) == pdTRUE) {
            run_command(command, station, state, queue, terminal);
        }
        station.poll(uptime());
        const auto result = terminal.poll(station.online(), esp_random());
        if (result && result->clock_anchor_failed) {
            ESP_LOGW(tag, "STEP9 CLOCK_ANCHOR_FAILED");
        }
        if (result && result->status != UploadStatus::idle && result->status != UploadStatus::progressed) {
            ESP_LOGW(tag, "STEP9 RETRY status=%d", static_cast<int>(result->status));
        }
    }
}
