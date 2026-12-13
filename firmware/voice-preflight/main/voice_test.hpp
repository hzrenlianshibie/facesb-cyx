#pragma once

#include <cstddef>

#include "esp_err.h"

esp_err_t prepare_voice_playback();
esp_err_t play_voice_phrase(const char *phrase, std::size_t &sample_count);
void set_voice_volume(int percent);
int get_voice_volume();
void register_voice_test_command();
