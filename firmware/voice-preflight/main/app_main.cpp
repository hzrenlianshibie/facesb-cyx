#include "board.hpp"
#include "camera.hpp"
#include "face_check.hpp"
#include "voice_test.hpp"

extern "C" void app_main()
{
    if (!check_board_memory() || !start_camera()) {
        return;
    }

    start_face_console();
    register_voice_test_command();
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
