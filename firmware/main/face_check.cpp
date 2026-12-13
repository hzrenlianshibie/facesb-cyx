#include "face_check.hpp"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstring>
#include <memory>

#include "dl_image_jpeg.hpp"
#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "freertos/queue.h"
#include "human_face_detect.hpp"
#include "human_face_recognition.hpp"

namespace {
constexpr auto tag = "face_check";
constexpr auto partition_label = "storage";
constexpr int max_profiles = 17;
constexpr int64_t target_us = 1'000'000;

#if CONFIG_HUMAN_FACE_FEAT_MBF_S8_V1
constexpr auto model_name = "MBF";
constexpr auto db_path = "/faces/mbf-bench.db";
#else
constexpr auto model_name = "MFN";
constexpr auto db_path = "/faces/mfn-bench.db";
#endif

enum class Action { status, enroll, recognize, clear };
QueueHandle_t commands = nullptr;
std::unique_ptr<HumanFaceDetect> detector;
std::unique_ptr<HumanFaceRecognizer> recognizer;
bool write_failed = false;

int submit_command(int argc, char **argv)
{
    Action action;
    if (std::strcmp(argv[0], "faces-clear") == 0) {
        if (argc != 2 || std::strcmp(argv[1], "YES") != 0) {
            ESP_LOGW(tag, "Use faces-clear YES to delete this model's test profiles");
            return 1;
        }
        action = Action::clear;
    } else {
        if (argc != 1) {
            return 1;
        }
        if (std::strcmp(argv[0], "faces") == 0) {
            action = Action::status;
        } else if (std::strcmp(argv[0], "enroll") == 0) {
            action = Action::enroll;
        } else {
            action = Action::recognize;
        }
    }
    if (xQueueSend(commands, &action, 0) != pdTRUE) {
        ESP_LOGW(tag, "A command is already waiting. Retry after it completes.");
        return 1;
    }
    return 0;
}

bool storage_is_blank()
{
    const auto *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                      ESP_PARTITION_SUBTYPE_DATA_SPIFFS,
                                                      partition_label);
    if (!partition) {
        return false;
    }

    // Auto-format is allowed only on a fully erased partition.
    std::array<uint8_t, 1024> block{};
    for (size_t offset = 0; offset < partition->size; offset += block.size()) {
        if (esp_partition_read(partition, offset, block.data(), block.size()) != ESP_OK ||
            std::any_of(block.begin(), block.end(), [](uint8_t byte) { return byte != 0xff; })) {
            return false;
        }
    }
    return true;
}

bool prepare_models()
{
    if (recognizer) {
        return true;
    }
    const auto err = mount_face_storage();
    if (err != ESP_OK) {
        ESP_LOGE(tag, "STEP3 STORAGE_ERROR %s", esp_err_to_name(err));
        return false;
    }

    detector = std::make_unique<HumanFaceDetect>(HumanFaceDetect::MSRMNP_S8_V1, false);
    recognizer = std::make_unique<HumanFaceRecognizer>(
        db_path, static_cast<HumanFaceFeat::model_type_t>(CONFIG_DEFAULT_HUMAN_FACE_FEAT_MODEL), false);
    return true;
}
} // namespace

esp_err_t mount_face_storage()
{
    if (esp_spiffs_mounted(partition_label)) {
        return ESP_OK;
    }
    esp_vfs_spiffs_conf_t config{};
    config.base_path = "/faces";
    config.partition_label = partition_label;
    config.max_files = 3;
    auto err = esp_vfs_spiffs_register(&config);
    if (err == ESP_FAIL && storage_is_blank()) {
        config.format_if_mount_failed = true;
        err = esp_vfs_spiffs_register(&config);
    }
    return err;
}

void start_face_console()
{
    esp_console_repl_config_t config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    config.prompt = "attendance>";
    const esp_console_dev_uart_config_t uart = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    esp_console_repl_t *repl = nullptr;

    commands = xQueueCreate(1, sizeof(Action));
    if (!commands) {
        ESP_LOGE(tag, "STEP3 CONSOLE_ERROR no command queue");
        return;
    }
    auto err = esp_console_new_repl_uart(&uart, &config, &repl);
    const struct {
        const char *name;
        const char *help;
        const char *hint;
    } entries[] = {
        {"faces", "Load the models and show the test profile count", nullptr},
        {"enroll", "Enroll one face into a new test ID", nullptr},
        {"recognize", "Identify the face in the current camera frame", nullptr},
        {"faces-clear", "Delete this model's test profiles", "YES"},
    };
    for (const auto &entry : entries) {
        if (err == ESP_OK) {
            esp_console_cmd_t command{};
            command.command = entry.name;
            command.help = entry.help;
            command.hint = entry.hint;
            command.func = submit_command;
            err = esp_console_cmd_register(&command);
        }
    }
    if (err == ESP_OK) {
        err = esp_console_start_repl(repl);
    }
    if (err != ESP_OK) {
        ESP_LOGE(tag, "STEP3 CONSOLE_ERROR %s", esp_err_to_name(err));
    }
}

void process_face_command(const camera_fb_t *frame)
{
    Action action;
    if (!commands || xQueueReceive(commands, &action, 0) != pdTRUE || !prepare_models()) {
        return;
    }

    if (action == Action::clear) {
        const auto err = recognizer->clear_all_feats();
        write_failed = err != ESP_OK;
        if (write_failed) {
            ESP_LOGE(tag, "STEP3 CLEAR_ERROR %s", esp_err_to_name(err));
        } else {
            ESP_LOGI(tag, "STEP3 CLEARED model=%s", model_name);
        }
        return;
    }
    if (write_failed) {
        ESP_LOGE(tag, "STEP3 STORAGE_ERROR a previous write failed; clear the test profiles before retrying");
        return;
    }

    const int count = recognizer->get_num_feats();
    if (action == Action::status) {
        ESP_LOGI(tag, "STEP3 READY model=%s profiles=%d", model_name, count);
        return;
    }
    if (action == Action::enroll && count >= max_profiles) {
        ESP_LOGW(tag, "STEP3 PROFILE_LIMIT profiles=%d", count);
        return;
    }
    if (action == Action::recognize && count == 0) {
        ESP_LOGW(tag, "STEP3 NO_PROFILES");
        return;
    }
    if (!frame) {
        ESP_LOGW(tag, "STEP3 NO_FRAME retry the command");
        return;
    }

    const dl::image::jpeg_img_t jpeg{.data = frame->buf, .data_len = frame->len};
    auto image = dl::image::sw_decode_jpeg(jpeg, dl::image::DL_IMAGE_PIX_TYPE_RGB888);
    std::unique_ptr<void, decltype(&heap_caps_free)> decoded(image.data, heap_caps_free);
    if (!decoded) {
        ESP_LOGE(tag, "STEP3 DECODE_ERROR");
        return;
    }

    const int64_t started_us = esp_timer_get_time();
    const auto &faces = detector->run(image);
    if (faces.size() != 1) {
        ESP_LOGI(tag, "STEP3 %s faces=%zu", faces.empty() ? "NO_FACE" : "MULTIPLE_FACES", faces.size());
        return;
    }

    if (action == Action::enroll) {
        const auto err = recognizer->enroll(image, faces);
        if (err != ESP_OK) {
            write_failed = true;
            ESP_LOGE(tag, "STEP3 ENROLL_ERROR %s", esp_err_to_name(err));
            return;
        }
        const int enrolled = recognizer->get_num_feats();
        ESP_LOGI(tag, "STEP3 ENROLLED model=%s id=%d profiles=%d", model_name, enrolled, enrolled);
        return;
    }

    const auto matches = recognizer->recognize(image, faces);
    const int64_t elapsed_us = esp_timer_get_time() - started_us;
    const char *within_target = elapsed_us <= target_us ? "YES" : "NO";
    if (matches.empty()) {
        ESP_LOGI(tag, "STEP3 UNKNOWN model=%s latency_ms=%.1f within_1s=%s",
                 model_name, elapsed_us / 1000.0, within_target);
    } else {
        const auto &match = matches.front();
        ESP_LOGI(tag, "STEP3 MATCH model=%s id=%u score=%.3f latency_ms=%.1f within_1s=%s",
                 model_name, static_cast<unsigned>(match.id), match.similarity, elapsed_us / 1000.0,
                 within_target);
    }
}
