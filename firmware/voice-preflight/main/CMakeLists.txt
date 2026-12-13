set(baseline_main "${PROJECT_DIR}/baseline/main")
idf_component_register(
    SRCS "app_main.cpp" "${baseline_main}/board.cpp" "${baseline_main}/camera.cpp" "${baseline_main}/face_check.cpp"
    PRIV_REQUIRES console esp_driver_i2s esp_partition esp_psram esp_system spi_flash esp_timer spiffs
    PRIV_INCLUDE_DIRS "${baseline_main}"
)

include("${PROJECT_DIR}/voice-playback.cmake")
attendance_add_voice_playback("${PROJECT_DIR}/esp-sr-tts")
