#include "camera_attendance.hpp"
#include "attendance_terminal.hpp"
#include "automatic_checkin.hpp"
#include "board.hpp"
#include "camera.hpp"
#include "deferred_demo_post.hpp"
#include "device_commands_nvs.hpp"
#include "device_credentials_nvs.hpp"
#include "device_link.hpp"
#include "device_setup_idf.hpp"
#include "device_storage.hpp"
#include "face_check.hpp"
#include "face_feature_files.hpp"
#include "member_roster_nvs.hpp"
#include "management_button_idf.hpp"
#include "management_button.hpp"
#include "network_setup_portal.hpp"
#include "terminal_diagnostics.hpp"

#ifdef CONFIG_ATTENDANCE_CAMERA_FEEDBACK
#include "camera_feedback_idf.hpp"
#include "voice_test.hpp"
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <cinttypes>
#include <cstring>
#include <deque>
#include <memory>

#include "dl_image_jpeg.hpp"
#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "human_face_detect.hpp"
#include "human_face_recognition.hpp"
#include "nvs.h"

namespace {
using namespace attendance;

constexpr auto tag = "camera-attendance";
constexpr auto feature_prefix = "/faces/att-mfn-";

class SetupActivation final : public ActivationTransport {
public:
    explicit SetupActivation(std::string_view server) : server_(server) {}
    UploadResponse post_activate(std::string_view path, std::string_view body) override
    {
        return step9::activate_at(server_, path, body);
    }
private:
    std::string_view server_;
};
static_assert(CONFIG_DEFAULT_HUMAN_FACE_FEAT_MODEL == HumanFaceFeat::MFN_S8_V1,
              "The camera trial roster and feature files are for the MFN model.");

std::uint64_t uptime_ms()
{
    return static_cast<std::uint64_t>(esp_timer_get_time()) / 1000;
}

struct FeatureSample {
    RecognitionStatus status;
    const float *values = nullptr;
    std::size_t length = 0;
    int box_w = 0;
    int box_h = 0;
};

class CameraFeatureSource {
public:
    std::optional<FeatureSample> capture(const camera_fb_t *frame, bool allow_multiple = true)
    {
        if (!frame || !frame->buf || frame->len == 0) {
            return std::nullopt;
        }
        if (frame->format == PIXFORMAT_RGB565) {
            const std::size_t expected_bytes = static_cast<std::size_t>(frame->width) * frame->height * 2;
            if (frame->width == 0 || frame->height == 0 || frame->len < expected_bytes) {
                return std::nullopt;
            }
            const dl::image::img_t image{
                .data = frame->buf,
                .width = static_cast<std::uint16_t>(frame->width),
                .height = static_cast<std::uint16_t>(frame->height),
                .pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565BE,
            };
            return extract_from_image(image, allow_multiple);
        }
        if (frame->format == PIXFORMAT_JPEG && frame->len >= 4) {
            return capture_jpeg(frame->buf, frame->len, allow_multiple);
        }
        return std::nullopt;
    }

    std::optional<FeatureSample> capture_jpeg(const void *buf, std::size_t len, bool allow_multiple = false)
    {
        if (!buf || len < 4) {
            return std::nullopt;
        }
        const dl::image::jpeg_img_t jpeg{.data = const_cast<void *>(buf), .data_len = len};
        const auto image = dl::image::sw_decode_jpeg(jpeg, dl::image::DL_IMAGE_PIX_TYPE_RGB888);
        std::unique_ptr<void, decltype(&heap_caps_free)> decoded(image.data, heap_caps_free);
        if (!decoded) {
            return std::nullopt;
        }
        return extract_from_image(image, allow_multiple);
    }

private:
    std::optional<FeatureSample> extract_from_image(const dl::image::img_t &image, bool allow_multiple)
    {
        const auto &faces = detector_.run(image);
        if (faces.empty()) {
            return FeatureSample{RecognitionStatus::no_face};
        }
        if (!allow_multiple && faces.size() != 1) {
            return FeatureSample{RecognitionStatus::multiple_faces};
        }
        const dl::detect::result_t *best = nullptr;
        int filtered_w = 0;
        int filtered_h = 0;
        if (!allow_multiple) {
            best = &faces.front();
        } else {
            for (const auto &face : faces) {
                if (face.box.size() < 4) {
                    continue;
                }
                const int fw = face.box[2] - face.box[0];
                const int fh = face.box[3] - face.box[1];
                if (!usable_live_face_box(face.box[0], face.box[1], face.box[2], face.box[3],
                                          image.width, image.height)) {
                    if (fw * fh > filtered_w * filtered_h) {
                        filtered_w = fw;
                        filtered_h = fh;
                    }
                    continue;
                }
                if (!best || face.box_area() > best->box_area()) {
                    best = &face;
                }
            }
            if (!best) {
                static std::uint64_t last_filter_log_ms = 0;
                const auto now = uptime_ms();
                if (now - last_filter_log_ms >= 2000ULL) {
                    last_filter_log_ms = now;
                    ESP_LOGI(tag, "CAM_TRIAL FACE_FILTERED count=%zu box=%dx%d", faces.size(), filtered_w, filtered_h);
                }
                return FeatureSample{RecognitionStatus::no_face};
            }
        }
        const int box_w = best->box.size() >= 4 ? (best->box[2] - best->box[0]) : 0;
        const int box_h = best->box.size() >= 4 ? (best->box[3] - best->box[1]) : 0;
        auto *tensor = feature_model_.run(image, best->keypoint);
        if (!tensor || !tensor->data || tensor->dtype != dl::DATA_TYPE_FLOAT || tensor->size <= 0) {
            return std::nullopt;
        }
        return FeatureSample{RecognitionStatus::matched, static_cast<const float *>(tensor->data),
                             static_cast<std::size_t>(tensor->size), box_w, box_h};
    }

    HumanFaceDetect detector_{HumanFaceDetect::MSRMNP_S8_V1, false};
    HumanFaceFeat feature_model_{HumanFaceFeat::MFN_S8_V1, false};
};

class CameraUpload final : public UploadProgressServices {
public:
    CameraUpload(step9::PersistentState &progress, const MemberRoster &roster, const DeviceCredentials &credentials)
        : progress_(progress), roster_(roster), credentials_(credentials)
    {
    }
    std::string member_id(std::uint32_t key) override { return std::string(roster_.upload_id(key)); }
    std::uint64_t uptime_ms() const override { return ::uptime_ms(); }
    bool read_cursor(std::size_t &cursor) override { return progress_.read_cursor(cursor); }
    bool store_delivery(const UploadDelivery &delivery) override
    {
        if (!progress_.store_delivery(delivery)) {
            return false;
        }
        if (!delivery.commands.empty()) {
            pending_commands_.insert(pending_commands_.end(), delivery.commands.begin(), delivery.commands.end());
        }
        heartbeat_interval_s_ = delivery.heartbeat_interval_s;
        return true;
    }

    bool defer_post() const override { return true; }

    bool begin_post(std::string_view path, std::string_view body) override
    {
        return deferred_.begin(path, body, credentials_.device_token);
    }

    std::optional<UploadResponse> poll_post() override
    {
        auto response = deferred_.poll();
        if (response && response->status_code == 401) {
            unauthorized_ = true;
        }
        return response;
    }

    UploadResponse post_events(std::string_view path, std::string_view body) override
    {
        auto response = step9::http_post(path, body, credentials_.device_token);
        if (response.status_code == 401) {
            unauthorized_ = true;
        }
        return response;
    }

    std::vector<DeviceCommand> take_pending_commands()
    {
        auto out = std::move(pending_commands_);
        pending_commands_.clear();
        return out;
    }

    bool take_unauthorized()
    {
        const bool flagged = unauthorized_;
        unauthorized_ = false;
        return flagged;
    }

    std::uint32_t heartbeat_interval_s() const { return heartbeat_interval_s_; }

private:
    step9::PersistentState &progress_;
    const MemberRoster &roster_;
    const DeviceCredentials &credentials_;
    DeferredDemoPost deferred_;
    std::vector<DeviceCommand> pending_commands_;
    std::uint32_t heartbeat_interval_s_ = 60;
    bool unauthorized_ = false;
};

enum class NetOp { poll_commands, sync_roster, download_enroll_photo, send_ack };

struct NetRequest {
    NetOp op;
    std::string path;
    std::string body;
    std::string token;
    std::int64_t command_id = 0;
    std::uint32_t member_key = 0;
    bool append_angle = false;
};

struct NetReply {
    NetOp op;
    UploadResponse response;
    std::int64_t command_id = 0;
    std::uint32_t member_key = 0;
    bool append_angle = false;
};

class BackgroundNetWorker {
public:
    bool start()
    {
        req_queue_ = xQueueCreate(16, sizeof(NetRequest *));
        rep_queue_ = xQueueCreate(16, sizeof(NetReply *));
        if (!req_queue_ || !rep_queue_) {
            return false;
        }
        return xTaskCreatePinnedToCore(worker_entry, "cam_net", 8 * 1024, this, 1, &task_, 0) == pdPASS;
    }

    bool submit(NetRequest *req)
    {
        if (!req) {
            return false;
        }
        if (!req_queue_ || xQueueSend(req_queue_, &req, 0) != pdTRUE) {
            delete req;
            return false;
        }
        return true;
    }

    bool take_reply(std::unique_ptr<NetReply> &out)
    {
        NetReply *raw = nullptr;
        if (!rep_queue_ || xQueueReceive(rep_queue_, &raw, 0) != pdTRUE) {
            return false;
        }
        out.reset(raw);
        return true;
    }

private:
    static void worker_entry(void *arg)
    {
        static_cast<BackgroundNetWorker *>(arg)->run();
    }

    void run()
    {
        for (;;) {
            NetRequest *raw = nullptr;
            if (xQueueReceive(req_queue_, &raw, portMAX_DELAY) != pdTRUE || !raw) {
                continue;
            }
            std::unique_ptr<NetRequest> req(raw);
            auto reply = std::make_unique<NetReply>();
            reply->op = req->op;
            reply->command_id = req->command_id;
            reply->member_key = req->member_key;
            reply->append_angle = req->append_angle;
            if (req->op == NetOp::poll_commands) {
                const auto started = uptime_ms();
                reply->response = step9::http_get(req->path, req->token);
                reply->response.started_uptime_ms = started;
                reply->response.finished_uptime_ms = uptime_ms();
            } else if (req->op == NetOp::sync_roster) {
                reply->response = step9::http_get(req->path, req->token);
            } else if (req->op == NetOp::download_enroll_photo) {
                reply->response = step9::http_get_binary(req->path, req->token);
            } else {
                reply->response = step9::http_post(req->path, req->body, req->token);
            }
            NetReply *out = reply.release();
            if (xQueueSend(rep_queue_, &out, portMAX_DELAY) != pdTRUE) {
                delete out;
            }
        }
    }

    QueueHandle_t req_queue_ = nullptr;
    QueueHandle_t rep_queue_ = nullptr;
    TaskHandle_t task_ = nullptr;
};

class CameraCommandTransport final : public CommandTransport, public ActivationTransport {
public:
    CameraCommandTransport(const DeviceCredentials &credentials, BackgroundNetWorker &net)
        : credentials_(credentials), net_(net)
    {
    }
    UploadResponse get_commands(std::string_view) override
    {
        return {};
    }
    UploadResponse post_command_ack(std::string_view path, std::string_view body) override
    {
        auto *req = new NetRequest{NetOp::send_ack, std::string(path), std::string(body), credentials_.device_token};
        if (!net_.submit(req)) {
            return {};
        }
        return {200, std::string(body)};
    }
    UploadResponse post_activate(std::string_view path, std::string_view body) override
    {
        return step9::http_post(path, body, {});
    }

private:
    const DeviceCredentials &credentials_;
    BackgroundNetWorker &net_;
};

struct PendingRemoteEnroll {
    std::int64_t command_id = 0;
    std::uint32_t member_key = 0;
    bool append_angle = false;
};

struct RemoteEnrollQueue {
    static constexpr std::size_t max_pending = 16;
    std::deque<PendingRemoteEnroll> items;
    std::int64_t in_flight_command_id = 0;

    bool contains(std::int64_t command_id) const
    {
        if (in_flight_command_id == command_id) {
            return true;
        }
        return std::any_of(items.begin(), items.end(),
                           [command_id](const PendingRemoteEnroll &item) { return item.command_id == command_id; });
    }
};

class CameraMemberTarget final : public MemberCommandTarget {
public:
    CameraMemberTarget(const MemberRoster &roster, AttendanceTerminal &terminal, AutomaticCheckIn &automatic,
                       RemoteEnrollQueue &remote_enroll)
        : roster_(roster), terminal_(terminal), automatic_(automatic), remote_enroll_(remote_enroll)
    {
    }
    std::optional<std::uint32_t> find_member_key_by_user_id(std::string_view user_id) const override
    {
        const auto *entry = roster_.find_by_user_id(user_id);
        return entry ? std::optional<std::uint32_t>(entry->key) : std::nullopt;
    }
    MemberRemoval remove_member_by_key(std::uint32_t member_key) override
    {
        automatic_.reset_confirmation();
        return terminal_.remove(member_key);
    }
    bool queue_remote_photo_enroll(std::int64_t command_id, std::uint32_t member_key,
                                   bool append_angle = false) override
    {
        if (remote_enroll_.contains(command_id)) {
            return true;
        }
        if (remote_enroll_.items.size() >= RemoteEnrollQueue::max_pending) {
            return false;
        }
        automatic_.reset_confirmation();
        remote_enroll_.items.push_back({command_id, member_key, append_angle});
        ESP_LOGI(tag, "CAM_TRIAL REMOTE_PHOTO_ENROLL_START command_id=%" PRId64 " member=%" PRIu32 " angle=%d",
                 command_id, member_key, append_angle);
        return true;
    }

private:
    const MemberRoster &roster_;
    AttendanceTerminal &terminal_;
    AutomaticCheckIn &automatic_;
    RemoteEnrollQueue &remote_enroll_;
};

class SerialFeedback final : public CheckInFeedback {
public:
    SerialFeedback(TerminalDiagnostics &diagnostics, const DeviceCredentials &credentials)
        : diagnostics_(diagnostics), credentials_(credentials)
    {
    }
    void notify(const CheckInNotice &notice) override
    {
        diagnostics_.note_check_in(notice, uptime_ms());
        if (notice.status == CheckInStatus::recorded && notice.event) {
            ESP_LOGI(tag, "CAM_TRIAL SAVED event=%s-%" PRIu32 "-%" PRIu32 " member=%" PRIu32,
                     credentials_.device_id.c_str(), notice.event->boot_id, notice.event->sequence, notice.member_key);
        } else {
            ESP_LOGI(tag, "CAM_TRIAL CHECKIN status=%d member=%" PRIu32, static_cast<int>(notice.status), notice.member_key);
        }
    }
private:
    TerminalDiagnostics &diagnostics_;
    const DeviceCredentials &credentials_;
};

enum class Action {
    status, learn, add_angle, pause, resume, erase, clear_gallery, online, offline, wifi_open, wifi_close, wifi_try, wifi_bad, set_wifi, set_server, activate,
};
struct CameraCommand {
    Action action;
    std::uint32_t member_key;
    char arg1[DeviceCredentials::max_device_id_bytes + 1];
    char arg2[193];
};

constexpr struct {
    const char *name;
    const char *help;
    Action action;
} commands[] = {
    {"cam-status", "Show fixture keys and upload state", Action::status},
    {"cam-enroll", "Enroll a member from the camera frame (<member_key>)", Action::learn},
    {"cam-add-angle", "Append an extra camera angle template for a member (<member_key>)", Action::add_angle},
    {"cam-pause", "Pause automatic check-ins during local maintenance", Action::pause},
    {"cam-auto", "Resume automatic camera check-ins", Action::resume},
    {"cam-remove", "Disable a fixture and remove its feature files (key 7 or 8)", Action::erase},
    {"cam-clear-gallery", "Clear live learned gallery templates (-g1/-g2) for all members", Action::clear_gallery},
    {"cam-online", "Resume the saved Wi-Fi profile", Action::online},
    {"cam-offline", "Suspend Wi-Fi for this boot", Action::offline},
    {"cam-wifi-open", "Open the local management window for Wi-Fi testing", Action::wifi_open},
    {"cam-wifi-close", "Close the local management window", Action::wifi_close},
    {"cam-wifi-try", "Try the configured test profile and save it on success", Action::wifi_try},
    {"cam-wifi-bad", "Try the configured test profile with an incorrect password", Action::wifi_bad},
    {"cam-set-wifi", "Connect and save a 2.4GHz Wi-Fi profile (<ssid> [password])", Action::set_wifi},
    {"cam-set-server", "Set and save server base URL (<http(s)://host[:port][/prefix]>)", Action::set_server},
    {"cam-activate", "Activate this device with a one-time binding code (<device_id> <binding_code>)", Action::activate},
};

QueueHandle_t command_queue = nullptr;

int enqueue(int argc, char **argv)
{
    for (const auto &entry : commands) {
        if (std::strcmp(argv[0], entry.name) != 0) {
            continue;
        }
        CameraCommand command{};
        command.action = entry.action;
        if (entry.action == Action::activate) {
            if (argc != 3) {
                return 1;
            }
            const auto len1 = std::strlen(argv[1]);
            const auto len2 = std::strlen(argv[2]);
            if (len1 == 0 || len1 >= sizeof(command.arg1) || len2 == 0 || len2 >= sizeof(command.arg2)) {
                return 1;
            }
            std::memcpy(command.arg1, argv[1], len1 + 1);
            std::memcpy(command.arg2, argv[2], len2 + 1);
            return xQueueSend(command_queue, &command, 0) == pdTRUE ? 0 : 1;
        }
        if (entry.action == Action::set_wifi) {
            if (argc < 2 || argc > 3) {
                return 1;
            }
            const auto len1 = std::strlen(argv[1]);
            const auto len2 = argc == 3 ? std::strlen(argv[2]) : 0;
            if (len1 == 0 || len1 > WifiProfile::max_ssid_bytes || len2 > WifiProfile::max_password_bytes) {
                return 1;
            }
            std::memcpy(command.arg1, argv[1], len1 + 1);
            if (argc == 3) {
                std::memcpy(command.arg2, argv[2], len2 + 1);
            } else {
                command.arg2[0] = '\0';
            }
            return xQueueSend(command_queue, &command, 0) == pdTRUE ? 0 : 1;
        }
        if (entry.action == Action::set_server) {
            if (argc != 2) {
                return 1;
            }
            const auto len = std::strlen(argv[1]);
            if (len == 0 || len >= sizeof(command.arg2)) {
                return 1;
            }
            std::memcpy(command.arg2, argv[1], len + 1);
            return xQueueSend(command_queue, &command, 0) == pdTRUE ? 0 : 1;
        }
        const bool has_key = entry.action == Action::learn || entry.action == Action::add_angle || entry.action == Action::erase;
        if (argc != (has_key ? 2 : 1)) {
            return 1;
        }
        if (has_key) {
            const auto *end = argv[1] + std::strlen(argv[1]);
            const auto parsed = std::from_chars(argv[1], end, command.member_key);
            const bool valid_key = (entry.action == Action::learn || entry.action == Action::add_angle)
                ? (command.member_key > 0)
                : (command.member_key == 7 || command.member_key == 8);
            if (parsed.ec != std::errc{} || parsed.ptr != end || !valid_key) {
                return 1;
            }
        }
        return xQueueSend(command_queue, &command, 0) == pdTRUE ? 0 : 1;
    }
    return 1;
}

bool start_console()
{
    command_queue = xQueueCreate(8, sizeof(CameraCommand));
    if (!command_queue) {
        return false;
    }
    esp_console_repl_config_t repl_settings = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    const esp_console_dev_uart_config_t uart = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    repl_settings.prompt = "camera-trial>";
    esp_console_repl_t *repl = nullptr;
    if (esp_console_new_repl_uart(&uart, &repl_settings, &repl) != ESP_OK) {
        return false;
    }
    for (const auto &entry : commands) {
        esp_console_cmd_t cmd{};
        cmd.command = entry.name;
        cmd.help = entry.help;
        cmd.func = enqueue;
        if (esp_console_cmd_register(&cmd) != ESP_OK) {
            return false;
        }
    }
    return esp_console_start_repl(repl) == ESP_OK;
}

int load_saved_voice_volume()
{
    nvs_handle_t handle;
    if (nvs_open("att_cfg", NVS_READONLY, &handle) != ESP_OK) {
        return 60;
    }
    std::int32_t value = 60;
    const auto err = nvs_get_i32(handle, "voice_vol", &value);
    nvs_close(handle);
    return err == ESP_OK ? std::clamp(static_cast<int>(value), 0, 100) : 60;
}

void save_voice_volume(int percent)
{
    nvs_handle_t handle;
    if (nvs_open("att_cfg", NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    if (nvs_set_i32(handle, "voice_vol", static_cast<std::int32_t>(std::clamp(percent, 0, 100))) == ESP_OK) {
        nvs_commit(handle);
    }
    nvs_close(handle);
}

int load_saved_cooldown_seconds()
{
    nvs_handle_t handle;
    if (nvs_open("att_cfg", NVS_READONLY, &handle) != ESP_OK) {
        return 30;
    }
    std::int32_t value = 30;
    const auto err = nvs_get_i32(handle, "cooldown_s", &value);
    nvs_close(handle);
    return err == ESP_OK ? std::clamp(static_cast<int>(value), 1, 3600) : 30;
}

void save_cooldown_seconds(int seconds)
{
    nvs_handle_t handle;
    if (nvs_open("att_cfg", NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    if (nvs_set_i32(handle, "cooldown_s", static_cast<std::int32_t>(std::clamp(seconds, 1, 3600))) == ESP_OK) {
        nvs_commit(handle);
    }
    nvs_close(handle);
}

std::string load_saved_server_url()
{
    nvs_handle_t handle;
    if (nvs_open("att_cfg", NVS_READONLY, &handle) != ESP_OK) {
        return {};
    }
    std::array<char, 193> buf{};
    std::size_t len = buf.size();
    const auto err = nvs_get_str(handle, "server_url", buf.data(), &len);
    nvs_close(handle);
    if (err != ESP_OK || len <= 1) {
        return {};
    }
    return std::string(buf.data(), len - 1);
}

bool save_server_url(std::string_view url)
{
    nvs_handle_t handle;
    if (nvs_open("att_cfg", NVS_READWRITE, &handle) != ESP_OK) {
        return false;
    }
    std::string owned(url.begin(), url.end());
    const bool ok = nvs_set_str(handle, "server_url", owned.c_str()) == ESP_OK && nvs_commit(handle) == ESP_OK;
    nvs_close(handle);
    return ok;
}

void apply_remote_settings(int remote_volume, int remote_cooldown_s, AttendanceQueue &queue)
{
#ifdef CONFIG_ATTENDANCE_CAMERA_FEEDBACK
    if (remote_volume >= 0 && remote_volume != get_voice_volume()) {
        set_voice_volume(remote_volume);
        save_voice_volume(remote_volume);
        ESP_LOGI(tag, "CAM_TRIAL VOICE_VOLUME_SYNC volume=%d", remote_volume);
    }
#else
    (void)remote_volume;
#endif
    if (remote_cooldown_s >= 1) {
        const auto target_ms = static_cast<std::uint64_t>(remote_cooldown_s) * 1000ULL;
        if (target_ms != queue.interval_ms()) {
            queue.set_interval_ms(target_ms);
            save_cooldown_seconds(remote_cooldown_s);
            ESP_LOGI(tag, "CAM_TRIAL COOLDOWN_SYNC seconds=%d", remote_cooldown_s);
        }
    }
}

bool stage_trial_members(MemberRoster &members)
{
    const RosterMember fixtures[] = {{7, 501, "DEMO-01", "示例成员一"}, {8, 502, "DEMO-02", "示例成员二"}};
    for (const auto &fixture : fixtures) {
        const auto *current = members.find(fixture.key);
        if (current ? current->user_id != fixture.user_id || current->face_id != fixture.face_id
                    : !members.add_identity(fixture)) {
            return false;
        }
    }
    return true;
}

class WifiOnlySetup final : public LocalMemberActions {
public:
    MemberActionResult perform(MemberAction, std::uint32_t) override { return MemberActionResult::not_found; }
};

void try_wifi_profile(DeviceSetup &setup, bool bad_password)
{
    WifiProfile profile{CONFIG_ATTENDANCE_STEP9_WIFI_SSID, CONFIG_ATTENDANCE_STEP9_WIFI_PASSWORD};
    if (!profile.valid() || (bad_password && profile.password.empty())) {
        ESP_LOGW(tag, "CAM_TRIAL TEST_PROFILE_REQUIRED");
        return;
    }
    if (bad_password) {
        profile.password.front() = profile.password.front() == 'a' ? 'b' : 'a';
    }
    ESP_LOGI(tag, "CAM_TRIAL WIFI_REQUEST %s", wifi_request_name(setup.configure_wifi(profile, uptime_ms())));
}

void report_wifi(const DeviceSetup &setup, std::uint64_t now_ms)
{
    ESP_LOGI(tag, "CAM_TRIAL WIFI_STATE wifi=%s change=%s management=%s", wifi_state_name(setup.wifi_state()),
             wifi_change_name(setup.wifi_change()), setup.management_open(now_ms) ? "open" : "closed");
}

std::optional<FeatureSample> capture_frame(CameraFeatureSource &source, bool allow_multiple = true)
{
    auto *frame = esp_camera_fb_get();
    const auto sample = source.capture(frame, allow_multiple);
    if (frame) {
        esp_camera_fb_return(frame);
    }
    return sample;
}

bool enroll_from_camera(std::uint32_t member_key, CameraFeatureSource &source, FaceFeatureFiles &features)
{
    const auto sample = capture_frame(source, false);
    return sample && sample->status == RecognitionStatus::matched && features.enroll(member_key, sample->values, sample->length);
}

std::optional<FaceObservation> observe_camera(CameraFeatureSource &source, const FaceFeatureFiles &features,
                                              std::vector<float> *matched_feature = nullptr)
{
    if (matched_feature) {
        matched_feature->clear();
    }
    const auto sample = capture_frame(source, true);
    if (!sample) {
        return std::nullopt;
    }
    if (sample->status != RecognitionStatus::matched) {
        return FaceObservation{sample->status};
    }
    RecognitionDetail detail;
    const auto observation = features.recognize(sample->values, sample->length, &detail);
    if (observation && observation->status == RecognitionStatus::unrecognized) {
        static std::uint64_t last_miss_log_ms = 0;
        const auto now = uptime_ms();
        if (now - last_miss_log_ms >= 2000ULL) {
            last_miss_log_ms = now;
            ESP_LOGI(tag, "CAM_TRIAL RECOGNIZE_MISS box=%dx%d m1=%" PRIu32 " s1=%.2f m2=%" PRIu32 " s2=%.2f cached=%zu",
                     sample->box_w, sample->box_h, detail.top_key, detail.top_score,
                     detail.second_key, detail.second_score, features.cached_count());
        }
    }
    if (matched_feature && observation && observation->status == RecognitionStatus::matched) {
        matched_feature->assign(sample->values, sample->values + sample->length);
    }
    return observation;
}

void run_camera_ai_loop()
{
    if (!check_board_memory() || !start_camera(PIXFORMAT_RGB565) || mount_face_storage() != ESP_OK) {
        return;
    }
    step9::EventPartition partition;
    step9::PersistentState saved(step9::QueueOwner::camera_trial);
    const auto boot_id = saved.begin_boot(partition);
    NvsMemberRosterStorage storage;
    MemberRoster roster(storage);
    NvsCommandHistoryStorage command_history_storage;
    CompletedCommandLog completed_commands(command_history_storage);
    NvsDeviceCredentialStore credential_store;
    DeviceCredentials credentials{step9::demo_device_id, "demo-terminal-key"};
    const char *credential_source = "demo";
    bool credential_revoked = false;
    const auto cred_load = credential_store.load(credentials);
    if (cred_load == CredentialLoad::found) {
        credential_source = "nvs";
    } else if (cred_load == CredentialLoad::error) {
        credential_source = "error";
        credential_revoked = true;
        ESP_LOGW(tag, "CAM_TRIAL CREDENTIAL_STORAGE_ERROR");
    } else {
        credentials = {step9::demo_device_id, "demo-terminal-key"};
    }
#ifdef CONFIG_ATTENDANCE_CAMERA_FEEDBACK
    set_voice_volume(load_saved_voice_volume());
    static CameraFeedbackOutputs outputs;
    outputs.start();
#endif
    command_history_storage.scope(credential_store.server_url(), credentials.device_id);
    static BackgroundNetWorker net_worker;
    if (!boot_id || !roster.open() || !completed_commands.open() || !stage_trial_members(roster)
        || !start_console() || !net_worker.start()) {
        ESP_LOGE(tag, "CAM_TRIAL INIT_FAILED");
        return;
    }
    const auto saved_url = credential_store.server_url().empty() ? load_saved_server_url() : credential_store.server_url();
    if (!saved_url.empty()) {
        (void)step9::set_server_url_override(saved_url);
    }
    const auto initial_cooldown_ms = static_cast<std::uint64_t>(load_saved_cooldown_seconds()) * 1000ULL;
    AttendanceQueue queue(partition, *boot_id, initial_cooldown_ms, &saved);
    AttendanceClock clock(saved, *boot_id);
    CameraFeatureSource source;
    FaceFeatureFiles features(roster, feature_prefix);
    CameraUpload upload(saved, roster, credentials);
    CameraCommandTransport command_transport(credentials, net_worker);
    static NvsWifiProfileStore wifi_storage(trial_wifi_profile_namespace);
    static EspWifiStation station;
    WifiOnlySetup wifi_only;
    DeviceSetup setup(wifi_storage, station, wifi_only);
    TerminalDiagnostics diagnostics;
    SerialFeedback report(diagnostics, credentials);
#ifdef CONFIG_ATTENDANCE_CAMERA_FEEDBACK
    CommittedFeedback feedback(roster, report, outputs);
#else
    auto &feedback = report;
#endif
    AttendanceTerminal terminal(queue, roster, roster, features, feedback, credentials.device_id, upload, clock);
    setup.start(uptime_ms());
    AutomaticCheckIn automatic(AutomaticCheckIn::fast_sample_interval_ms);
    RemoteEnrollQueue pending_enroll;
    CameraMemberTarget command_target(roster, terminal, automatic, pending_enroll);
    CameraManagement management(setup, automatic);
    static BootManagementButton boot_button;
    const bool boot_button_ready = boot_button.start();
    if (!boot_button_ready) {
        ESP_LOGW(tag, "CAM_TRIAL BOOT_BUTTON_UNAVAILABLE");
    }
    for (const auto key : {7u, 8u}) {
        if (roster.member_state(key) == MemberState::removal_pending) {
            ESP_LOGI(tag, "CAM_TRIAL REMOVAL_RESUME member=%u result=%d", key, static_cast<int>(terminal.remove(key)));
        }
    }
    ESP_LOGI(tag, "CAM_TRIAL READY members=7,8 boot=%" PRIu32 " auto=1", *boot_id);
    auto wifi_state = setup.wifi_state();
    auto wifi_change = setup.wifi_change();
    bool management_open = false;
    report_wifi(setup, uptime_ms());
    bool observation_failed = false;
    bool observation_seen = false;
    std::uint64_t next_command_poll_ms = 0;
    std::uint64_t next_roster_sync_ms = 0;
    bool poll_in_flight = false;
    bool roster_in_flight = false;
    bool repoll_commands_after_roster = false;
    bool enroll_download_in_flight = false;
    bool poll_clock_logged = false;
    NetworkSetupPortal portal;
    bool portal_open = false;
    bool portal_wifi_testing = false;
    std::uint64_t reboot_at = 0;
    for (;;) {
        const auto loop_ms = uptime_ms();
        if (reboot_at) {
            if (loop_ms >= reboot_at) esp_restart();
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        management.poll(loop_ms);
        while (boot_button.take_toggle()) {
            management.toggle(uptime_ms());
            if (management.allowed(uptime_ms()) && station.open_setup_ap(CONFIG_ATTENDANCE_SETUP_AP_PASSWORD)) {
                portal_open = portal.start();
                if (!portal_open) station.close_setup_ap();
                if (portal_open && setup.wifi_state() == WifiState::online) portal.report("online");
            }
        }
        if (portal_open && !management.allowed(uptime_ms())) {
            portal.stop();
            station.close_setup_ap();
            portal_open = portal_wifi_testing = false;
        }
        if (portal_wifi_testing && setup.wifi_change() != WifiChange::testing) {
            portal.report(wifi_change_name(setup.wifi_change()));
            portal_wifi_testing = false;
        }
        SetupRequest request{};
        if (portal.take(request) && management.allowed(uptime_ms())) {
            if (!request.bind) {
                const auto result = setup.configure_wifi({request.first, request.second}, uptime_ms());
                portal_wifi_testing = result == WifiRequest::accepted;
                portal.report(portal_wifi_testing ? "testing" : wifi_request_name(result));
            } else if (setup.wifi_state() != WifiState::online) {
                portal.report("offline");
            } else {
                const auto server = step9::canonical_server_url(request.first);
                if (server.empty()) {
                    portal.report("invalid_input");
                    continue;
                }
                if (server != step9::active_server_url() || request.second != credentials.device_id) {
                    std::size_t cursor = 0;
                    QueueSnapshot snapshot;
                    if (!saved.read_cursor(cursor) || queue.inspect(cursor, snapshot) != QueueStatus::ok
                        || snapshot.pending_events != 0) {
                        portal.report("pending_events");
                        // Allow the existing link to drain the queue before a later retry.
                        continue;
                    }
                }
                const auto previous = credential_store.server_url();
                SetupActivation transport(server);
                DeviceCredentials bound;
                portal.report("queued");
                credential_store.bind_server(server);
                const auto status = activate_device(request.second, request.third, transport, credential_store, bound);
                portal.report(activation_status_name(status));
                if (status == ActivationStatus::activated) {
                    reboot_at = uptime_ms() + 3000;
                    continue;
                }
                credential_store.bind_server(previous);
            }
        }
        CameraCommand command{};
        if (xQueueReceive(command_queue, &command, pdMS_TO_TICKS(50)) == pdTRUE) {
            switch (command.action) {
            case Action::status: {
                std::size_t cursor = 0;
                const bool cursor_valid = saved.read_cursor(cursor);
                ESP_LOGI(tag, "CAM_TRIAL STATUS online=%d cursor_valid=%d cursor=%zu roster=%d auto=%d",
                         setup.wifi_state() == WifiState::online, cursor_valid, cursor, roster.healthy(), automatic.enabled());
                report_wifi(setup, uptime_ms());
                QueueSnapshot snapshot;
                const auto queue_status = cursor_valid ? queue.inspect(cursor, snapshot) : QueueStatus::io_error;
                if (queue_status == QueueStatus::ok) {
                    ESP_LOGI(tag, "CAM_TRIAL QUEUE valid=1 pending=%zu free_slots=%zu capacity_slots=%zu occupied_slots=%zu retained_events=%zu",
                             snapshot.pending_events, snapshot.free_slots, snapshot.capacity_slots,
                             snapshot.occupied_slots, snapshot.retained_events);
                } else {
                    ESP_LOGW(tag, "CAM_TRIAL QUEUE valid=0 reason=%s", cursor_valid ? queue_status_name(queue_status) : "checkpoint_unreadable");
                }
                ESP_LOGI(tag, "CAM_TRIAL DIAGNOSTICS uptime_ms=%" PRIu64 " management_remaining_ms=%" PRIu64
                         " boot_button=%s endpoint_configured=%d server=%s camera=%s heap_free=%zu heap_min=%zu",
                         uptime_ms(), setup.management_remaining_ms(uptime_ms()), boot_button_ready ? "ready" : "unavailable",
                         step9::demo_endpoint_configured(), step9::active_server_url().c_str(),
                         !observation_seen ? "not_sampled" : observation_failed ? "failed" : "ok",
                         heap_caps_get_free_size(MALLOC_CAP_8BIT), heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
                if (diagnostics.check_in) {
                    const auto &last = *diagnostics.check_in;
                    ESP_LOGI(tag, "CAM_TRIAL LAST_CHECKIN status=%s member=%" PRIu32 " uptime_ms=%" PRIu64,
                             checkin_status_name(last.status), last.member_key, last.uptime_ms);
                } else {
                    ESP_LOGI(tag, "CAM_TRIAL LAST_CHECKIN status=never");
                }
                if (diagnostics.upload) {
                    const auto &last = *diagnostics.upload;
                    ESP_LOGI(tag, "CAM_TRIAL LAST_UPLOAD status=%s clock_anchor_failed=%d uptime_ms=%" PRIu64,
                             upload_status_name(last.status), last.clock_anchor_failed, last.uptime_ms);
                } else {
                    ESP_LOGI(tag, "CAM_TRIAL LAST_UPLOAD status=never");
                }
#ifdef CONFIG_ATTENDANCE_CAMERA_FEEDBACK
                ESP_LOGI(tag, "CAM_TRIAL OUTPUT light=%s voice=%s", output_state_name(outputs.light_state()),
                         output_state_name(outputs.voice_state()));
#else
                ESP_LOGI(tag, "CAM_TRIAL OUTPUT light=disabled voice=disabled");
#endif
                ESP_LOGI(tag, "CAM_TRIAL CREDENTIALS source=%s device=%s revoked=%d completed_commands=%zu",
                         credential_source, credentials.device_id.c_str(), credential_revoked,
                         completed_commands.entries().size());
                for (const auto &member : roster.entries()) {
                    ESP_LOGI(tag, "CAM_TRIAL MEMBER key=%" PRIu32 " state=%d enrolled=%d", member.key,
                             static_cast<int>(member.state), member.bank != FaceBank::none);
                }
                break;
            }
            case Action::learn: {
                if (!management.allowed(uptime_ms())) {
                    ESP_LOGW(tag, "CAM_TRIAL MANAGEMENT_REQUIRED");
                    break;
                }
                automatic.reset_confirmation();
                const bool enrolled = enroll_from_camera(command.member_key, source, features);
                ESP_LOGI(tag, "CAM_TRIAL ENROLL member=%" PRIu32 " ok=%d", command.member_key, enrolled);
                break;
            }
            case Action::add_angle: {
                if (!management.allowed(uptime_ms())) {
                    ESP_LOGW(tag, "CAM_TRIAL MANAGEMENT_REQUIRED");
                    break;
                }
                automatic.reset_confirmation();
                const auto sample = capture_frame(source, false);
                const bool ok = sample && sample->status == RecognitionStatus::matched
                    && features.add_gallery_angle(command.member_key, sample->values, sample->length);
                ESP_LOGI(tag, "CAM_TRIAL ADD_ANGLE member=%" PRIu32 " ok=%d templates=%zu",
                         command.member_key, ok, features.template_count(command.member_key));
                break;
            }
            case Action::pause:
                automatic.set_enabled(false);
                ESP_LOGI(tag, "CAM_TRIAL AUTO_PAUSED");
                break;
            case Action::resume:
                if (management.allowed(uptime_ms())) {
                    ESP_LOGW(tag, "CAM_TRIAL CLOSE_MANAGEMENT_FIRST");
                    break;
                }
                automatic.set_enabled(true);
                ESP_LOGI(tag, "CAM_TRIAL AUTO_ENABLED");
                break;
            case Action::erase:
                if (!management.allowed(uptime_ms())) {
                    ESP_LOGW(tag, "CAM_TRIAL MANAGEMENT_REQUIRED");
                    break;
                }
                automatic.reset_confirmation();
                ESP_LOGI(tag, "CAM_TRIAL REMOVAL member=%" PRIu32 " result=%d", command.member_key,
                         static_cast<int>(terminal.remove(command.member_key)));
                break;
            case Action::clear_gallery:
                automatic.reset_confirmation();
                ESP_LOGI(tag, "CAM_TRIAL GALLERY_CLEARED members=%zu", features.clear_all_galleries());
                break;
            case Action::online: setup.set_wifi_enabled(true, uptime_ms()); break;
            case Action::offline: setup.set_wifi_enabled(false, uptime_ms()); break;
            case Action::wifi_open: management.open(uptime_ms()); break;
            case Action::wifi_close: management.close(uptime_ms()); break;
            case Action::wifi_try: try_wifi_profile(setup, false); break;
            case Action::wifi_bad: try_wifi_profile(setup, true); break;
            case Action::set_wifi: {
                const WifiProfile profile{command.arg1, command.arg2};
                if (!profile.valid()) {
                    ESP_LOGW(tag, "CAM_TRIAL WIFI_INVALID_PROFILE");
                    break;
                }
                ESP_LOGI(tag, "CAM_TRIAL WIFI_REQUEST %s", wifi_request_name(setup.configure_wifi(profile, uptime_ms())));
                break;
            }
            case Action::set_server: {
                if (!management.allowed(uptime_ms())) {
                    ESP_LOGW(tag, "CAM_TRIAL MANAGEMENT_REQUIRED");
                    break;
                }
                if (!credential_store.server_url().empty()) {
                    ESP_LOGW(tag, "CAM_TRIAL SERVER_SET_REQUIRES_NETWORK_REBIND");
                    break;
                }
                if (!step9::set_server_url_override(command.arg2) || !save_server_url(step9::active_server_url())) {
                    ESP_LOGW(tag, "CAM_TRIAL SERVER_SET_FAILED");
                    break;
                }
                next_command_poll_ms = 0;
                next_roster_sync_ms = 0;
                ESP_LOGI(tag, "CAM_TRIAL SERVER_SET url=%s", step9::active_server_url().c_str());
                break;
            }
            case Action::activate: {
                if (!management.allowed(uptime_ms())) {
                    ESP_LOGW(tag, "CAM_TRIAL MANAGEMENT_REQUIRED");
                    break;
                }
                if (setup.wifi_state() != WifiState::online || !step9::demo_endpoint_configured()) {
                    ESP_LOGW(tag, "CAM_TRIAL ACTIVATE_OFFLINE");
                    break;
                }
                const std::string previous_id = credentials.device_id;
                DeviceCredentials activated;
                const auto status = activate_device(command.arg1, command.arg2, command_transport, credential_store, activated);
                if (status == ActivationStatus::activated) {
                    const bool id_changed = previous_id != activated.device_id;
                    credentials = std::move(activated);
                    credential_source = "nvs";
                    credential_revoked = false;
                    next_command_poll_ms = 0;
                    next_roster_sync_ms = 0;
                    ESP_LOGI(tag, "CAM_TRIAL ACTIVATE status=activated device=%s reboot_required=%d",
                             credentials.device_id.c_str(), id_changed);
                } else {
                    ESP_LOGW(tag, "CAM_TRIAL ACTIVATE status=%s", activation_status_name(status));
                }
                break;
            }
            }
        }
        const auto sample_ms = uptime_ms();
        management.poll(sample_ms);
        if (!pending_enroll.items.empty() && !enroll_download_in_flight && setup.wifi_state() == WifiState::online
            && step9::demo_endpoint_configured() && !credential_revoked) {
            const auto next_item = pending_enroll.items.front();
            std::string path(device_enroll_photo_prefix);
            path += std::to_string(next_item.command_id);
            auto *req = new NetRequest{NetOp::download_enroll_photo, std::move(path), {}, credentials.device_token,
                                       next_item.command_id, next_item.member_key, next_item.append_angle};
            pending_enroll.items.pop_front();
            if (net_worker.submit(req)) {
                pending_enroll.in_flight_command_id = next_item.command_id;
                enroll_download_in_flight = true;
            }
        }
        std::unique_ptr<NetReply> net_reply;
        while (net_worker.take_reply(net_reply)) {
            if (net_reply->op == NetOp::send_ack) {
                if (net_reply->response.status_code == 401) {
                    credential_revoked = true;
                    ESP_LOGW(tag, "CAM_TRIAL CREDENTIAL_REVOKED re-activate required");
                }
            } else if (net_reply->op == NetOp::download_enroll_photo) {
                enroll_download_in_flight = false;
                pending_enroll.in_flight_command_id = 0;
                const auto &photo_resp = net_reply->response;
                bool unauth = false;
                if (photo_resp.status_code == 401) {
                    credential_revoked = true;
                } else if (photo_resp.status_code != 200 || photo_resp.body.empty()) {
                    (void)send_command_ack(net_reply->command_id, false, "photo_download_failed",
                                           command_transport, unauth);
                } else {
                    const auto sample = source.capture_jpeg(photo_resp.body.data(), photo_resp.body.size());
                    const bool enrolled_ok = sample && sample->status == RecognitionStatus::matched
                        && (net_reply->append_angle
                            ? features.add_gallery_angle(net_reply->member_key, sample->values, sample->length)
                            : features.enroll(net_reply->member_key, sample->values, sample->length));
                    if (!sample) {
                        (void)send_command_ack(net_reply->command_id, false, "photo_decode_failed",
                                               command_transport, unauth);
                    } else if (sample->status == RecognitionStatus::no_face) {
                        (void)send_command_ack(net_reply->command_id, false, "photo_no_face",
                                               command_transport, unauth);
                    } else if (sample->status == RecognitionStatus::multiple_faces) {
                        (void)send_command_ack(net_reply->command_id, false, "photo_multiple_faces",
                                               command_transport, unauth);
                    } else if (enrolled_ok) {
                        (void)completed_commands.mark_completed(net_reply->command_id);
                        (void)send_command_ack(net_reply->command_id, true, {}, command_transport, unauth);
                        ESP_LOGI(tag, "CAM_TRIAL REMOTE_PHOTO_ENROLL_DONE command_id=%" PRId64 " member=%" PRIu32 " angle=%d templates=%zu",
                                 net_reply->command_id, net_reply->member_key, net_reply->append_angle,
                                 features.template_count(net_reply->member_key));
                    } else {
                        (void)send_command_ack(net_reply->command_id, false, "photo_enroll_storage_failed",
                                               command_transport, unauth);
                    }
                }
                if (unauth) {
                    credential_revoked = true;
                }
            } else if (net_reply->op == NetOp::poll_commands) {
                poll_in_flight = false;
                const auto interval_ms = static_cast<std::uint64_t>(upload.heartbeat_interval_s()) * 1000ULL;
                const auto &cmd_resp = net_reply->response;
                if (cmd_resp.status_code == 401) {
                    credential_revoked = true;
                    next_command_poll_ms = uptime_ms() + 10000ULL;
                    ESP_LOGW(tag, "CAM_TRIAL CREDENTIAL_REVOKED re-activate required");
                } else if (cmd_resp.status_code != 200) {
                    next_command_poll_ms = uptime_ms() + 10000ULL;
                } else {
                    std::optional<std::int64_t> server_time_ms;
                    int remote_volume = -1;
                    int remote_cooldown_s = -1;
                    const auto parsed = parse_commands_json(cmd_resp.body, &server_time_ms, &remote_volume, &remote_cooldown_s);
                    if (!parsed) {
                        next_command_poll_ms = uptime_ms() + 10000ULL;
                    } else {
                        apply_remote_settings(remote_volume, remote_cooldown_s, queue);
                        if (server_time_ms && cmd_resp.finished_uptime_ms >= cmd_resp.started_uptime_ms
                            && cmd_resp.finished_uptime_ms != 0) {
                            const auto midpoint = cmd_resp.started_uptime_ms
                                + (cmd_resp.finished_uptime_ms - cmd_resp.started_uptime_ms) / 2;
                            if (clock.synchronize(midpoint, *server_time_ms) && !poll_clock_logged) {
                                poll_clock_logged = true;
                                ESP_LOGI(tag, "CAM_TRIAL CLOCK_SYNC source=poll boot=%" PRIu32, *boot_id);
                            }
                        }
                        const auto summary = process_device_commands(
                            *parsed, credentials.device_id, completed_commands, command_target, command_transport);
                        next_command_poll_ms = uptime_ms() + (summary.ok ? (interval_ms > 0 ? interval_ms : 60000ULL) : 10000ULL);
                        if (summary.unauthorized) {
                            credential_revoked = true;
                            ESP_LOGW(tag, "CAM_TRIAL CREDENTIAL_REVOKED re-activate required");
                        } else if (summary.received > 0 || !summary.ok) {
                            ESP_LOGI(tag, "CAM_TRIAL COMMANDS source=poll received=%zu completed=%zu dup=%zu retried=%zu failed=%zu",
                                     summary.received, summary.completed, summary.already_completed, summary.retried, summary.failed);
                        }
                        if (summary.retried > 0 && !roster_in_flight) {
                            repoll_commands_after_roster = true;
                            next_roster_sync_ms = 0;
                        }
                    }
                }
            } else if (net_reply->op == NetOp::sync_roster) {
                roster_in_flight = false;
                const auto &roster_resp = net_reply->response;
                if (roster_resp.status_code == 401) {
                    credential_revoked = true;
                    ESP_LOGW(tag, "CAM_TRIAL CREDENTIAL_REVOKED re-activate required");
                } else if (roster_resp.status_code == 200) {
                    int remote_volume = -1;
                    int remote_cooldown_s = -1;
                    if (const auto parsed = parse_roster_json(roster_resp.body, &remote_volume, &remote_cooldown_s)) {
                        std::vector<RosterSyncItem> items;
                        items.reserve(parsed->size());
                        for (const auto &entry : *parsed) {
                            items.push_back({entry.user_id, entry.spoken_name});
                        }
                        if (roster.sync_from_server(items)) {
                            ESP_LOGI(tag, "CAM_TRIAL ROSTER_SYNC count=%zu", items.size());
                            if (repoll_commands_after_roster) {
                                repoll_commands_after_roster = false;
                                next_command_poll_ms = 0;
                            }
                        }
                        apply_remote_settings(remote_volume, remote_cooldown_s, queue);
                    }
                }
            }
        }
        if (automatic.capture_due(sample_ms)) {
            std::vector<float> matched_feature;
            const auto observation = observe_camera(source, features, &matched_feature);
            if (!observation && !observation_failed) {
                ESP_LOGW(tag, "CAM_TRIAL CAMERA_OR_FEATURE_ERROR");
            }
            observation_failed = !observation;
            observation_seen = true;
            if (const auto check_in = automatic.observe(observation)) {
                const auto check_status = terminal.check_in(*check_in, sample_ms);
                if (check_status == CheckInStatus::recorded && !matched_feature.empty()) {
                    if (const auto member_key = roster.member_key(check_in->face_id)) {
                        if (features.learn_live_sample(*member_key, matched_feature.data(),
                                                       matched_feature.size(), check_in->score)) {
                            ESP_LOGI(tag, "CAM_TRIAL LIVE_GALLERY_LEARN member=%" PRIu32 " templates=%zu score=%.2f",
                                     *member_key, features.template_count(*member_key), check_in->score);
                        }
                    }
                }
            }
        }
        const auto now_ms = uptime_ms();
        management.poll(now_ms);
        station.poll(setup, now_ms);
        if (wifi_state != setup.wifi_state() || wifi_change != setup.wifi_change()
            || management_open != management.allowed(now_ms)) {
            wifi_state = setup.wifi_state();
            wifi_change = setup.wifi_change();
            management_open = management.allowed(now_ms);
            report_wifi(setup, now_ms);
        }
        const bool link_ready = wifi_state == WifiState::online && step9::demo_endpoint_configured() && !credential_revoked;
        const auto result = terminal.poll(link_ready, esp_random());
        if (upload.take_unauthorized()) {
            credential_revoked = true;
            ESP_LOGW(tag, "CAM_TRIAL CREDENTIAL_REVOKED re-activate required");
        }
        if (result) diagnostics.note_upload(*result, uptime_ms());
        if (result && (result->status != UploadStatus::idle || result->clock_anchor_failed)) {
            ESP_LOGI(tag, "CAM_TRIAL UPLOAD status=%d clock_anchor_failed=%d",
                     static_cast<int>(result->status), result->clock_anchor_failed);
        }
        auto piggybacked = upload.take_pending_commands();
        if (!piggybacked.empty() && link_ready && !credential_revoked) {
            const auto summary = process_device_commands(piggybacked, credentials.device_id, completed_commands,
                                                         command_target, command_transport);
            if (summary.unauthorized) {
                credential_revoked = true;
                ESP_LOGW(tag, "CAM_TRIAL CREDENTIAL_REVOKED re-activate required");
            }
            ESP_LOGI(tag, "CAM_TRIAL COMMANDS source=upload received=%zu completed=%zu dup=%zu retried=%zu failed=%zu",
                     summary.received, summary.completed, summary.already_completed, summary.retried, summary.failed);
            if (summary.retried > 0 && !roster_in_flight) {
                repoll_commands_after_roster = true;
                next_roster_sync_ms = 0;
            }
        } else if (link_ready && !credential_revoked && !poll_in_flight && now_ms >= next_command_poll_ms) {
            auto *req = new NetRequest{NetOp::poll_commands, std::string(device_commands_path), {}, credentials.device_token};
            if (net_worker.submit(req)) {
                poll_in_flight = true;
            }
        }
        if (link_ready && !credential_revoked && !roster_in_flight && now_ms >= next_roster_sync_ms) {
            constexpr std::uint64_t roster_sync_interval_ms = 5ULL * 60ULL * 1000ULL;
            next_roster_sync_ms = now_ms + roster_sync_interval_ms;
            auto *req = new NetRequest{NetOp::sync_roster, std::string(device_roster_path), {}, credentials.device_token};
            if (net_worker.submit(req)) {
                roster_in_flight = true;
            }
        }
    }
}

void camera_ai_entry(void *waiter)
{
    run_camera_ai_loop();
    if (waiter) {
        xTaskNotifyGive(static_cast<TaskHandle_t>(waiter));
    }
    vTaskDelete(nullptr);
}
} // namespace

void run_camera_attendance()
{
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    if (xTaskCreatePinnedToCore(camera_ai_entry, "cam_ai", 16 * 1024, self, 2, nullptr, 1) == pdPASS) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        return;
    }
    run_camera_ai_loop();
}
