#include "attendance_clock.hpp"

#include <algorithm>
#include <array>
#include <limits>

namespace attendance {
namespace {

constexpr int epoch_year = 1970;
constexpr int last_event_year = 9998;
constexpr std::int64_t milliseconds_per_day = 86400000;
constexpr auto max_uptime_ms = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

bool is_digit(char character)
{
    return character >= '0' && character <= '9';
}

int read_digits(std::string_view text, std::size_t start, std::size_t length)
{
    int number = 0;
    for (const char digit : text.substr(start, length)) {
        if (!is_digit(digit)) {
            return -1;
        }
        number = number * 10 + (digit - '0');
    }
    return number;
}

constexpr int leap_days_before(int year)
{
    const int previous = year - 1;
    return previous / 4 - previous / 100 + previous / 400;
}

constexpr int days_since_epoch(int year)
{
    return (year - epoch_year) * 365 + leap_days_before(year) - leap_days_before(epoch_year);
}

constexpr auto max_event_time_ms = days_since_epoch(last_event_year + 1) * milliseconds_per_day - 1;

std::array<int, 12> month_lengths(int year)
{
    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    return {31, leap ? 29 : 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
}

std::optional<int> read_timezone(std::string_view suffix)
{
    if (suffix == "Z") {
        return 0;
    }
    if (suffix.size() != 6 || (suffix.front() != '+' && suffix.front() != '-') || suffix[3] != ':') {
        return std::nullopt;
    }
    const int hours = read_digits(suffix, 1, 2);
    const int minutes = read_digits(suffix, 4, 2);
    if (hours < 0 || hours > 23 || minutes < 0 || minutes > 59) {
        return std::nullopt;
    }
    const int offset = hours * 60 + minutes;
    return suffix.front() == '+' ? offset : -offset;
}

void write_digits(std::string &text, std::size_t start, std::size_t length, int value)
{
    for (std::size_t position = start + length; position > start; --position) {
        text[position - 1] = static_cast<char>('0' + (value % 10));
        value /= 10;
    }
}

bool valid_anchor(const ClockAnchor &anchor)
{
    return anchor.uptime_ms <= max_uptime_ms && anchor.utc_ms >= 0 && anchor.utc_ms <= max_event_time_ms;
}

} // namespace

AttendanceClock::AttendanceClock(ClockAnchorStore &store, std::uint32_t boot_id)
    : store_(store), boot_id_(boot_id)
{
}

bool AttendanceClock::synchronize(std::uint64_t uptime_ms, std::int64_t utc_ms)
{
    const ClockAnchor candidate{uptime_ms, utc_ms};
    std::optional<ClockAnchor> current;
    if (!valid_anchor(candidate) || !store_.read(boot_id_, current)) {
        return false;
    }
    if (current) {
        return valid_anchor(*current);
    }
    return store_.save(boot_id_, candidate);
}

bool AttendanceClock::event_time(const Event &event, EventTime &time) const
{
    std::optional<ClockAnchor> anchor;
    if (!store_.read(event.boot_id, anchor)) {
        return false;
    }
    time = {};
    if (!anchor) {
        return true;
    }
    if (!valid_anchor(*anchor) || event.uptime_ms > max_uptime_ms) {
        return false;
    }

    const auto elapsed = static_cast<std::int64_t>(event.uptime_ms) - static_cast<std::int64_t>(anchor->uptime_ms);
    if (elapsed < -anchor->utc_ms || elapsed > max_event_time_ms - anchor->utc_ms) {
        return true;
    }

    time = {elapsed < 0 ? TimeState::backfilled : TimeState::synced, anchor->utc_ms + elapsed};
    return true;
}

std::optional<std::int64_t> parse_server_time(std::string_view timestamp)
{
    if (timestamp.size() < 20 || timestamp[4] != '-' || timestamp[7] != '-' || timestamp[10] != 'T'
        || timestamp[13] != ':' || timestamp[16] != ':') {
        return std::nullopt;
    }
    const int year = read_digits(timestamp, 0, 4);
    const int month = read_digits(timestamp, 5, 2);
    const int day = read_digits(timestamp, 8, 2);
    const int hours = read_digits(timestamp, 11, 2);
    const int minutes = read_digits(timestamp, 14, 2);
    const int seconds = read_digits(timestamp, 17, 2);
    if (year < epoch_year || month < 1 || month > 12 || day < 1 || hours < 0 || hours > 23
        || minutes < 0 || minutes > 59 || seconds < 0 || seconds > 59) {
        return std::nullopt;
    }
    const auto month_days = month_lengths(year);
    if (day > month_days[month - 1]) {
        return std::nullopt;
    }

    std::size_t zone_at = 19;
    int milliseconds = 0;
    if (timestamp[zone_at] == '.') {
        const auto fraction_at = ++zone_at;
        while (zone_at < timestamp.size() && is_digit(timestamp[zone_at])) {
            ++zone_at;
        }
        if (fraction_at == zone_at) {
            return std::nullopt;
        }
        const auto precision = std::min<std::size_t>(3, zone_at - fraction_at);
        milliseconds = read_digits(timestamp, fraction_at, precision);
        for (std::size_t index = precision; index < 3; ++index) {
            milliseconds *= 10;
        }
    }
    const auto timezone = read_timezone(timestamp.substr(zone_at));
    if (!timezone) {
        return std::nullopt;
    }

    std::int64_t days = days_since_epoch(year) + day - 1;
    for (int index = 0; index < month - 1; ++index) {
        days += month_days[index];
    }
    const auto utc_seconds = ((days * 24 + hours) * 60 + minutes - *timezone) * 60 + seconds;
    return utc_seconds * 1000 + milliseconds;
}

std::string format_occurred_at(std::int64_t utc_ms)
{
    if (utc_ms < 0 || utc_ms > max_event_time_ms) {
        return {};
    }
    const auto days = static_cast<int>(utc_ms / milliseconds_per_day);
    int year = epoch_year + days / 365;
    while (days_since_epoch(year) > days) {
        --year;
    }
    int day_of_year = days - days_since_epoch(year);
    const auto month_days = month_lengths(year);
    int month = 0;
    while (day_of_year >= month_days[month]) {
        day_of_year -= month_days[month];
        ++month;
    }
    const auto day_ms = static_cast<int>(utc_ms % milliseconds_per_day);
    std::string text = "0000-00-00T00:00:00.000Z";
    write_digits(text, 0, 4, year);
    write_digits(text, 5, 2, month + 1);
    write_digits(text, 8, 2, day_of_year + 1);
    write_digits(text, 11, 2, day_ms / 3600000);
    write_digits(text, 14, 2, day_ms / 60000 % 60);
    write_digits(text, 17, 2, day_ms / 1000 % 60);
    write_digits(text, 20, 3, day_ms % 1000);
    return text;
}

} // namespace attendance
