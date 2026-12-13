set(sources "app_main.cpp" "attendance_checkin.cpp" "attendance_clock.cpp" "attendance_members.cpp"
            "attendance_queue.cpp" "attendance_retry.cpp" "attendance_terminal.cpp" "attendance_transfer.cpp"
            "attendance_upload.cpp" "device_commands.cpp" "device_credentials.cpp" "device_setup.cpp")
# Discover demo dependencies before the ESP-IDF configuration pass selects the entry point.
set(private_requires console esp_driver_gpio esp_driver_i2s esp_driver_rmt esp_event esp_http_client esp_http_server esp_hw_support
                     esp_netif esp_partition esp_timer esp_wifi mbedtls nvs_flash esp_psram esp_system spi_flash spiffs)
set(private_includes "")

if(CONFIG_ATTENDANCE_INTEGRATION_DEMO OR CONFIG_ATTENDANCE_CAMERA_TRIAL)
    set(demo "${CMAKE_CURRENT_SOURCE_DIR}/../step9-preflight/main")
    list(APPEND sources "${demo}/device_link.cpp" "${demo}/device_storage.cpp")
    set(private_includes "${demo}")
endif()

if(CONFIG_ATTENDANCE_INTEGRATION_DEMO)
    list(APPEND sources "${demo}/attendance_demo.cpp")
else()
    list(APPEND sources "board.cpp" "camera.cpp" "face_check.cpp")
endif()

if(CONFIG_ATTENDANCE_CAMERA_TRIAL)
    list(APPEND sources "automatic_checkin.cpp" "camera_attendance.cpp" "deferred_demo_post.cpp"
                        "device_commands_nvs.cpp" "device_credentials_nvs.cpp"
                        "face_feature_files.cpp" "member_roster.cpp" "member_roster_nvs.cpp" "device_setup_idf.cpp"
                        "management_button.cpp" "management_button_idf.cpp" "terminal_diagnostics.cpp"
                        "network_setup_portal.cpp")
endif()
if(CONFIG_ATTENDANCE_CAMERA_FEEDBACK)
    list(APPEND sources "camera_feedback_idf.cpp" "committed_feedback.cpp")
endif()

idf_component_register(SRCS ${sources} INCLUDE_DIRS "." PRIV_REQUIRES ${private_requires}
                       PRIV_INCLUDE_DIRS ${private_includes})

if(CONFIG_ATTENDANCE_CAMERA_FEEDBACK)
    set(ATTENDANCE_TTS_ROOT "${PROJECT_DIR}/voice-preflight/esp-sr-tts" CACHE PATH "Prepared ESP-SR TTS assets")
    include("${PROJECT_DIR}/voice-preflight/voice-playback.cmake")
    attendance_add_voice_playback("${ATTENDANCE_TTS_ROOT}")
endif()
