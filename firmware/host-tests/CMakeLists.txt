cmake_minimum_required(VERSION 3.22)
project(attendance_host_tests LANGUAGES CXX)

enable_testing()
add_executable(attendance_queue_test attendance_queue_test.cpp ../main/attendance_queue.cpp)
add_test(NAME attendance_queue
         COMMAND attendance_queue_test "${CMAKE_CURRENT_BINARY_DIR}/simulated-flash")
add_executable(attendance_clock_test attendance_clock_test.cpp ../main/attendance_clock.cpp)
add_test(NAME attendance_clock
         COMMAND attendance_clock_test "${CMAKE_CURRENT_BINARY_DIR}/simulated-clock")
add_executable(attendance_retry_test attendance_retry_test.cpp ../main/attendance_retry.cpp)
add_test(NAME attendance_retry COMMAND attendance_retry_test)
add_executable(attendance_reclaim_test attendance_reclaim_test.cpp ../main/attendance_queue.cpp)
add_test(NAME attendance_reclaim
         COMMAND attendance_reclaim_test "${CMAKE_CURRENT_BINARY_DIR}/simulated-reclaim")
add_executable(attendance_checkin_test attendance_checkin_test.cpp ../main/attendance_checkin.cpp
               ../main/attendance_queue.cpp)
add_test(NAME attendance_checkin
         COMMAND attendance_checkin_test "${CMAKE_CURRENT_BINARY_DIR}/simulated-checkin")
add_executable(automatic_checkin_test automatic_checkin_test.cpp ../main/automatic_checkin.cpp
               ../main/attendance_checkin.cpp ../main/attendance_queue.cpp)
add_test(NAME automatic_checkin COMMAND automatic_checkin_test "${CMAKE_CURRENT_BINARY_DIR}/simulated-auto-checkin")
add_executable(attendance_members_test attendance_members_test.cpp ../main/attendance_members.cpp
               ../main/attendance_checkin.cpp ../main/attendance_queue.cpp)
add_test(NAME attendance_members
         COMMAND attendance_members_test "${CMAKE_CURRENT_BINARY_DIR}/simulated-member-removal")
add_executable(member_roster_test member_roster_test.cpp ../main/member_roster.cpp ../main/attendance_members.cpp
               ../main/attendance_checkin.cpp ../main/attendance_queue.cpp ../main/face_feature_files.cpp
               ../main/committed_feedback.cpp)
add_test(NAME member_roster COMMAND member_roster_test "${CMAKE_CURRENT_BINARY_DIR}/simulated-roster")
add_executable(device_setup_test device_setup_test.cpp ../main/device_setup.cpp)
add_test(NAME device_setup
         COMMAND device_setup_test "${CMAKE_CURRENT_BINARY_DIR}/simulated-device-setup")
add_executable(management_button_test management_button_test.cpp ../main/management_button.cpp
               ../main/automatic_checkin.cpp ../main/device_setup.cpp)
add_test(NAME management_button COMMAND management_button_test)
add_executable(terminal_diagnostics_test terminal_diagnostics_test.cpp ../main/terminal_diagnostics.cpp
               ../main/attendance_queue.cpp)
add_test(NAME terminal_diagnostics COMMAND terminal_diagnostics_test "${CMAKE_CURRENT_BINARY_DIR}/simulated-diagnostics.bin")
set(host_test_targets attendance_queue_test attendance_clock_test attendance_retry_test attendance_reclaim_test
                      attendance_checkin_test automatic_checkin_test attendance_members_test member_roster_test device_setup_test
                      management_button_test terminal_diagnostics_test)

set(ATTENDANCE_SERVER_PYTHON "" CACHE FILEPATH "Python with attendance server dependencies installed")
if(ATTENDANCE_SERVER_PYTHON)
    enable_language(C)
    include(FetchContent)
    if(POLICY CMP0135)
        cmake_policy(SET CMP0135 NEW)
    endif()
    set(ENABLE_CJSON_TEST OFF CACHE BOOL "Build upstream cJSON tests")
    set(CJSON_OVERRIDE_BUILD_SHARED_LIBS ON CACHE BOOL "Set cJSON linkage independently")
    set(CJSON_BUILD_SHARED_LIBS OFF CACHE BOOL "Build cJSON as a shared library")
    FetchContent_Declare(attendance_cjson
        URL "https://components-file.espressif.com/components/espressif/cjson/1.7.19~2/download/6abd1ce4-76b5-434f-b3c2-e0d51f6734f3.zip"
        URL_HASH SHA256=a87ffc378cefd2346eaca749a428679ef6627ace809a88cdd702c8be04356c47
        TLS_VERIFY TRUE
        SOURCE_SUBDIR cJSON)
    FetchContent_MakeAvailable(attendance_cjson)

    add_executable(attendance_upload_test attendance_upload_test.cpp ../main/attendance_queue.cpp
                   ../main/attendance_checkin.cpp ../main/attendance_clock.cpp ../main/attendance_members.cpp
                   ../main/attendance_retry.cpp ../main/attendance_terminal.cpp
                   ../main/attendance_transfer.cpp ../main/attendance_upload.cpp)
    target_include_directories(attendance_upload_test PRIVATE "${attendance_cjson_SOURCE_DIR}/cJSON")
    target_link_libraries(attendance_upload_test PRIVATE cjson)
    list(APPEND host_test_targets attendance_upload_test)
    add_executable(camera_link_test camera_link_test.cpp ../main/attendance_queue.cpp
                   ../main/attendance_checkin.cpp ../main/attendance_clock.cpp ../main/attendance_members.cpp
                   ../main/attendance_retry.cpp ../main/attendance_terminal.cpp ../main/attendance_transfer.cpp
                   ../main/attendance_upload.cpp ../main/automatic_checkin.cpp ../main/device_setup.cpp)
    target_include_directories(camera_link_test PRIVATE "${attendance_cjson_SOURCE_DIR}/cJSON")
    target_link_libraries(camera_link_test PRIVATE cjson)
    list(APPEND host_test_targets camera_link_test)
    add_test(NAME camera_link COMMAND camera_link_test "${CMAKE_CURRENT_BINARY_DIR}/simulated-camera-link")
    add_executable(terminal_soak_test terminal_soak_test.cpp ../main/attendance_queue.cpp
                   ../main/attendance_checkin.cpp ../main/attendance_clock.cpp ../main/attendance_members.cpp
                   ../main/attendance_retry.cpp ../main/attendance_terminal.cpp ../main/attendance_transfer.cpp
                   ../main/attendance_upload.cpp ../main/automatic_checkin.cpp ../main/member_roster.cpp
                   ../main/face_feature_files.cpp)
    target_include_directories(terminal_soak_test PRIVATE "${attendance_cjson_SOURCE_DIR}/cJSON")
    target_link_libraries(terminal_soak_test PRIVATE cjson)
    list(APPEND host_test_targets terminal_soak_test)
    add_test(NAME terminal_soak COMMAND terminal_soak_test "${CMAKE_CURRENT_BINARY_DIR}/simulated-soak")
    set_tests_properties(terminal_soak PROPERTIES TIMEOUT 90)
    add_test(NAME attendance_upload_protocol
             COMMAND attendance_upload_test "${CMAKE_CURRENT_BINARY_DIR}/simulated-upload")
    add_test(NAME attendance_upload_http
             COMMAND "${ATTENDANCE_SERVER_PYTHON}" -B "${CMAKE_CURRENT_SOURCE_DIR}/attendance_upload_http.py"
                     "$<TARGET_FILE:attendance_upload_test>")
    set_tests_properties(attendance_upload_http PROPERTIES TIMEOUT 45)
    add_test(NAME attendance_service_step6
             COMMAND "${ATTENDANCE_SERVER_PYTHON}" -B "${CMAKE_CURRENT_SOURCE_DIR}/attendance_service_step6.py")
    set_tests_properties(attendance_service_step6 PROPERTIES TIMEOUT 45)
    add_test(NAME attendance_member_invites COMMAND "${ATTENDANCE_SERVER_PYTHON}" -B -m verification.member_invites)
    set_tests_properties(attendance_member_invites PROPERTIES
                         WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../../server" TIMEOUT 45)
    add_test(NAME attendance_service_v3
             COMMAND "${ATTENDANCE_SERVER_PYTHON}" -B -m verification.acceptance)
    set_tests_properties(attendance_service_v3 PROPERTIES
                        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../../server" TIMEOUT 90)
    add_executable(device_v3_test device_v3_test.cpp ../main/attendance_clock.cpp ../main/attendance_members.cpp
                   ../main/attendance_queue.cpp ../main/attendance_upload.cpp ../main/device_commands.cpp
                   ../main/device_credentials.cpp ../main/face_feature_files.cpp ../main/member_roster.cpp)
    target_include_directories(device_v3_test PRIVATE "${attendance_cjson_SOURCE_DIR}/cJSON")
    target_link_libraries(device_v3_test PRIVATE cjson)
    list(APPEND host_test_targets device_v3_test)
    add_test(NAME device_v3_protocol COMMAND device_v3_test)
    add_test(NAME device_v3_http
             COMMAND "${ATTENDANCE_SERVER_PYTHON}" -B "${CMAKE_CURRENT_SOURCE_DIR}/attendance_v3_http.py"
                     "$<TARGET_FILE:device_v3_test>")
    set_tests_properties(device_v3_http PROPERTIES TIMEOUT 45)
    add_test(NAME attendance_response_budget
             COMMAND "${ATTENDANCE_SERVER_PYTHON}" -B -m verification.response_budget)
    set_tests_properties(attendance_response_budget PROPERTIES
                        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../../server" TIMEOUT 15)
endif()

foreach(host_test IN LISTS host_test_targets)
    target_include_directories(${host_test} PRIVATE ../main)
    target_compile_features(${host_test} PRIVATE cxx_std_17)
    if(MSVC)
        target_compile_options(${host_test} PRIVATE /W4 /WX)
    else()
        target_compile_options(${host_test} PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
endforeach()
