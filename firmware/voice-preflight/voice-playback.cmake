function(attendance_add_voice_playback tts_root)
    set(tts_dir "${tts_root}/esp-tts/esp_tts_chinese")
    set(voice_source "${tts_dir}/esp_tts_voice_data_xiaole.dat")
    if(NOT EXISTS "${voice_source}" OR NOT EXISTS "${tts_dir}/esp32s3/libesp_tts_chinese.a"
       OR NOT EXISTS "${tts_dir}/esp32s3/libvoice_set_xiaole.a")
        message(FATAL_ERROR "Prepare the pinned ESP-SR TTS assets before building voice playback: ${tts_root}")
    endif()

    add_prebuilt_library(voice_preflight_tts "${tts_dir}/esp32s3/libesp_tts_chinese.a"
        PRIV_REQUIRES esp_libc log)
    add_prebuilt_library(voice_preflight_xiaole "${tts_dir}/esp32s3/libvoice_set_xiaole.a")
    target_link_libraries(${COMPONENT_LIB} PRIVATE voice_preflight_tts voice_preflight_xiaole)
    target_sources(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/main/voice_test.cpp")
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/main" "${tts_dir}/include"
        "${CMAKE_CURRENT_BINARY_DIR}")

    set(voice_image "${BUILD_DIR}/xiaole.dat")
    file(SIZE "${voice_source}" voice_bytes)
    partition_table_get_partition_info(voice_space "--partition-name voice_data" "size")
    if(NOT voice_space OR voice_bytes GREATER voice_space)
        message(FATAL_ERROR "xiaole needs ${voice_bytes} bytes; voice_data has ${voice_space}-byte partition")
    endif()
    file(READ "${voice_source}" voice_prefix LIMIT 16 HEX)
    string(REGEX REPLACE "(..)" "0x\\1, " voice_prefix_bytes "${voice_prefix}")
    configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/main/voice_data_config.hpp.in" voice_data_config.hpp @ONLY)
    configure_file("${voice_source}" "${voice_image}" COPYONLY)
    esptool_py_flash_to_partition(flash "voice_data" "${voice_image}")
    message(STATUS "Voice data: ${voice_bytes} bytes in a ${voice_space}-byte partition")
endfunction()
