#include "voice_test.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>

#include "driver/i2s_std.h"
#include "esp_console.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "voice_data_config.hpp"

extern "C" {
#include "esp_tts.h"
#include "esp_tts_voice_template.h"
}

namespace {
constexpr auto tag = "voice_test";
constexpr char test_phrase[] = "测试打卡成功";
constexpr unsigned sample_rate_hz = 16'000;
constexpr unsigned speech_speed = 3;
constexpr unsigned dma_descriptors = 4;
constexpr unsigned block_frames = 256;
constexpr int max_gain_q8 = 192; // 75% full scale at 100% setting to avoid clipping.
constexpr uint32_t write_timeout_ms = 1000;
std::atomic<bool> playback_active{false};
std::atomic<int> voice_volume_percent{60};

struct Playback {
    esp_partition_mmap_handle_t mapping{};
    const void *mapped_data = nullptr;
    esp_tts_voice_t *voice = nullptr;
    esp_tts_handle_t tts = nullptr;
    i2s_chan_handle_t tx = nullptr;
    bool initialized = false;

    void reset()
    {
        if (tx) {
            i2s_del_channel(tx);
            tx = nullptr;
        }
        if (tts) {
            esp_tts_destroy(tts);
            tts = nullptr;
        }
        if (voice) {
            esp_tts_voice_set_free(voice);
            voice = nullptr;
        }
        if (mapped_data) {
            esp_partition_munmap(mapping);
            mapped_data = nullptr;
            mapping = {};
        }
        initialized = false;
    }

    ~Playback() { reset(); }
};

Playback &persistent_playback()
{
    static Playback instance;
    return instance;
}

SemaphoreHandle_t playback_mutex()
{
    static SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
    return mutex;
}

esp_err_t open_voice(Playback &playback)
{
    const auto *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                     ESP_PARTITION_SUBTYPE_ANY, "voice_data");
    if (!partition || partition->size < voice_data_bytes) {
        ESP_LOGE(tag, "STEP4 FAIL voice_data partition missing or too small");
        return ESP_ERR_NOT_FOUND;
    }
    const auto result = esp_partition_mmap(partition, 0, voice_data_bytes,
                                           ESP_PARTITION_MMAP_DATA, &playback.mapped_data,
                                           &playback.mapping);
    if (result != ESP_OK) {
        return result;
    }
    if (std::memcmp(playback.mapped_data, voice_data_prefix, sizeof(voice_data_prefix)) != 0) {
        ESP_LOGE(tag, "STEP4 FAIL voice_data does not match the packaged model");
        return ESP_ERR_INVALID_CRC;
    }
    playback.voice = esp_tts_voice_set_init(&esp_tts_voice_template,
                                            const_cast<void *>(playback.mapped_data));
    if (!playback.voice) {
        return ESP_FAIL;
    }
    playback.tts = esp_tts_create(playback.voice);
    return playback.tts ? ESP_OK : ESP_FAIL;
}

esp_err_t open_i2s(Playback &playback)
{
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    channel.dma_desc_num = dma_descriptors;
    channel.dma_frame_num = block_frames;
    channel.auto_clear = true;
    auto result = i2s_new_channel(&channel, &playback.tx, nullptr);
    if (result != ESP_OK) {
        return result;
    }

    i2s_std_config_t config{};
    config.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate_hz);
    config.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    config.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    config.gpio_cfg.bclk = GPIO_NUM_42;
    config.gpio_cfg.ws = GPIO_NUM_41;
    config.gpio_cfg.dout = GPIO_NUM_47;
    config.gpio_cfg.din = I2S_GPIO_UNUSED;
    return i2s_channel_init_std_mode(playback.tx, &config);
}

esp_err_t ensure_prepared_locked(Playback &playback)
{
    if (playback.initialized) {
        return ESP_OK;
    }
    auto result = open_voice(playback);
    if (result == ESP_OK) {
        result = open_i2s(playback);
    }
    if (result != ESP_OK) {
        playback.reset();
        return result;
    }
    playback.initialized = true;
    return ESP_OK;
}

esp_err_t write_samples(i2s_chan_handle_t tx, const int16_t *stereo, size_t frames)
{
    const size_t bytes = frames * 2 * sizeof(int16_t);
    size_t written = 0;
    const auto result = i2s_channel_write(tx, stereo, bytes, &written, write_timeout_ms);
    return result == ESP_OK && written != bytes ? ESP_FAIL : result;
}

esp_err_t play_phrase(const char *phrase, size_t &sample_count)
{
    auto *mutex = playback_mutex();
    if (!mutex) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(mutex, portMAX_DELAY);
    struct MutexGuard {
        SemaphoreHandle_t m;
        ~MutexGuard() { xSemaphoreGive(m); }
    } lock{mutex};

    auto &playback = persistent_playback();
    auto result = ensure_prepared_locked(playback);
    if (result != ESP_OK) {
        return result;
    }
    esp_tts_stream_reset(playback.tts);
    if (esp_tts_parse_chinese(playback.tts, phrase) != 1) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    result = i2s_channel_enable(playback.tx);
    if (result != ESP_OK) {
        return result;
    }
    struct TxGuard {
        i2s_chan_handle_t ch;
        ~TxGuard() { i2s_channel_disable(ch); }
    } tx_guard{playback.tx};

    std::array<int16_t, block_frames * 2> stereo{};
    for (;;) {
        int samples = 0;
        const short *pcm = esp_tts_stream_play(playback.tts, &samples, speech_speed);
        if (samples == 0) {
            break;
        }
        if (!pcm || samples < 0) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        const auto available = static_cast<size_t>(samples);
        const int vol = std::clamp(voice_volume_percent.load(std::memory_order_relaxed), 0, 100);
        const int gain_q8 = (vol * max_gain_q8) / 100;
        for (size_t offset = 0; offset < available;) {
            const size_t frames = std::min(stereo.size() / 2, available - offset);
            for (size_t i = 0; i < frames; ++i) {
                const int scaled = (static_cast<int>(pcm[offset + i]) * gain_q8) >> 8;
                const auto sample = static_cast<int16_t>(std::clamp(scaled, -32768, 32767));
                stereo[2 * i] = sample;
                stereo[2 * i + 1] = sample;
            }
            result = write_samples(playback.tx, stereo.data(), frames);
            if (result != ESP_OK) {
                return result;
            }
            sample_count += frames;
            offset += frames;
        }
    }
    if (sample_count == 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    // Queue one DMA ring of silence so the end of the phrase plays before disabling TX.
    stereo.fill(0);
    for (unsigned block = 0; block < dma_descriptors; ++block) {
        result = write_samples(playback.tx, stereo.data(), block_frames);
        if (result != ESP_OK) {
            return result;
        }
    }
    return ESP_OK;
}

void voice_task(void *)
{
    size_t samples = 0;
    const auto result = play_voice_phrase(test_phrase, samples);
    if (result == ESP_OK) {
        ESP_LOGI(tag, "STEP4 PCM_SENT phrase=%s samples=%zu rate_hz=%u volume=%d%%",
                 test_phrase, samples, sample_rate_hz, voice_volume_percent.load(std::memory_order_relaxed));
    } else {
        ESP_LOGE(tag, "STEP4 FAIL playback error: %s", esp_err_to_name(result));
    }
    playback_active.store(false);
    vTaskDelete(nullptr);
}

int say_test(int argc, char **)
{
    if (argc != 1) {
        return 1;
    }
    if (playback_active.exchange(true)) {
        ESP_LOGW(tag, "STEP4 BUSY");
        return 1;
    }
    if (xTaskCreate(voice_task, "voice_test", 10 * 1024, nullptr, 3, nullptr) != pdPASS) {
        playback_active.store(false);
        ESP_LOGE(tag, "STEP4 FAIL unable to start playback task");
        return 1;
    }
    return 0;
}
} // namespace

esp_err_t prepare_voice_playback()
{
    auto *mutex = playback_mutex();
    if (!mutex) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(mutex, portMAX_DELAY);
    const auto result = ensure_prepared_locked(persistent_playback());
    xSemaphoreGive(mutex);
    return result;
}

esp_err_t play_voice_phrase(const char *phrase, std::size_t &sample_count)
{
    sample_count = 0;
    return phrase && *phrase ? play_phrase(phrase, sample_count) : ESP_ERR_INVALID_ARG;
}

void set_voice_volume(int percent)
{
    voice_volume_percent.store(std::clamp(percent, 0, 100), std::memory_order_relaxed);
}

int get_voice_volume()
{
    return voice_volume_percent.load(std::memory_order_relaxed);
}

void register_voice_test_command()
{
    esp_console_cmd_t command{};
    command.command = "say-test";
    command.help = "Play the offline Chinese test phrase over I2S";
    command.func = say_test;
    const auto result = esp_console_cmd_register(&command);
    if (result == ESP_OK) {
        ESP_LOGI(tag, "STEP4 COMMAND_READY say-test");
    } else {
        ESP_LOGE(tag, "STEP4 FAIL console registration: %s", esp_err_to_name(result));
    }
}
