set(firmware_main "${PROJECT_DIR}/../main")

idf_component_register(
    SRCS "app_main.cpp" "attendance_demo.cpp" "device_storage.cpp" "device_link.cpp"
         "${firmware_main}/attendance_checkin.cpp"
         "${firmware_main}/attendance_clock.cpp"
         "${firmware_main}/attendance_members.cpp"
         "${firmware_main}/attendance_queue.cpp"
         "${firmware_main}/attendance_retry.cpp"
         "${firmware_main}/attendance_terminal.cpp"
         "${firmware_main}/attendance_transfer.cpp"
         "${firmware_main}/attendance_upload.cpp"
    PRIV_INCLUDE_DIRS "${firmware_main}"
    PRIV_REQUIRES console esp_event esp_http_client esp_hw_support esp_netif
                  esp_partition esp_timer esp_wifi mbedtls nvs_flash
)
