#include "attendance_retry.hpp"
#include "file_flash.hpp"

#include <iostream>

int main()
{
    try {
        using attendance_test::require;
        attendance::UploadRetry retry;
        require(!retry.ready(false, 0) && retry.ready(true, 10), "send only once online");
        retry.failed(10, 250);
        require(!retry.ready(true, 1259) && retry.ready(true, 1260), "first retry waits one second plus jitter");
        retry.failed(1260, 0);
        require(!retry.ready(true, 3259) && retry.ready(true, 3260), "next failure doubles the retry interval");
        retry.failed(3260, 0);
        require(!retry.ready(false, 3300) && retry.ready(true, 3400), "reconnection immediately resumes work");
        retry.succeeded();
        require(retry.ready(true, 3401), "successful upload can drain the next batch immediately");
        retry.failed(3401, 0);
        require(!retry.ready(true, 4400) && retry.ready(true, 4401), "success resets the retry interval");

        constexpr std::uint64_t time = 5000;
        for (int attempt = 0; attempt < 16; ++attempt) {
            retry.failed(time, 999999);
        }
        require(!retry.ready(true, time + 599999) && retry.ready(true, time + 600000),
                "backoff plus jitter never exceeds ten minutes");
        std::cout << "PASS offline pause, reconnect, capped exponential backoff and jitter\n";
    } catch (const std::exception &error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
