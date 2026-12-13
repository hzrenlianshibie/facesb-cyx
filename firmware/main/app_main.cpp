#include "sdkconfig.h"

#ifdef CONFIG_ATTENDANCE_INTEGRATION_DEMO
#include "attendance_demo.hpp"
#include "esp_log.h"

extern "C" void app_main()
{
    ESP_LOGI("attendance", "ATTENDANCE INTEGRATION_DEMO");
    step9::run_attendance_demo();
}
#elif defined(CONFIG_ATTENDANCE_CAMERA_TRIAL)
#include "camera_attendance.hpp"

extern "C" void app_main()
{
    run_camera_attendance();
}
#else
#include "board.hpp"
#include "camera.hpp"
#include "face_check.hpp"

extern "C" void app_main()
{
    if (!check_board_memory() || !start_camera()) {
        return;
    }

    start_face_console();
    CameraWatch camera_watch;
    for (;;) {
        auto *frame = esp_camera_fb_get();
        const bool valid = camera_watch.record(frame);
        process_face_command(valid ? frame : nullptr);
        if (frame) {
            esp_camera_fb_return(frame);
        }
    }
}
#endif
