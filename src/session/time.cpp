// SPDX-License-Identifier: AGPL-3.0-only
// The Instant <-> wall-clock projection for sessions: process monotonic anchor,
// TimePoint::now, to_instant with future-clock clamp, from_instant_with_wall,
// and RFC3339 local formatting & parsing.
// Rust origin: src/session/time.rs.

#include "marmel/session/session.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>

namespace marmel::session {
namespace {

// Howard Hinnant's civil-to-days algorithm (days since 1970-01-01).
std::int64_t days_from_civil(int year, unsigned month, unsigned day) noexcept {
    year -= (month <= 2) ? 1 : 0;
    const std::int64_t era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(year - era * 400);
    const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

bool is_leap_year(int year) noexcept {
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

unsigned days_in_month(int year, unsigned month) noexcept {
    static constexpr unsigned kDays[12] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31,
    };
    if (month < 1 || month > 12) return 0;
    if (month == 2 && is_leap_year(year)) return 29;
    return kDays[month - 1];
}

bool is_digit_char(char c) noexcept {
    return c >= '0' && c <= '9';
}

bool parse_uint_digits(std::string_view s, std::size_t& pos, std::size_t count, int& out) noexcept {
    if (pos + count > s.size()) return false;
    int val = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const char c = s[pos + i];
        if (!is_digit_char(c)) return false;
        val = val * 10 + (c - '0');
    }
    pos += count;
    out = val;
    return true;
}

std::tm local_tm_for(std::time_t t) noexcept {
    std::tm out{};
#ifdef _WIN32
    localtime_s(&out, &t);
#else
    localtime_r(&t, &out);
#endif
    return out;
}

std::tm utc_tm_for(std::time_t t) noexcept {
    std::tm out{};
#ifdef _WIN32
    gmtime_s(&out, &t);
#else
    gmtime_r(&t, &out);
#endif
    return out;
}

struct AnchorState {
    std::chrono::steady_clock::time_point instant;
    std::chrono::system_clock::time_point wall;
};

const AnchorState& process_anchor() {
    static const AnchorState kAnchor = [] {
        const auto instant = std::chrono::steady_clock::now();
        const auto wall = std::chrono::system_clock::now();
        return AnchorState{instant, wall};
    }();
    return kAnchor;
}

double elapsed_since(std::chrono::steady_clock::time_point anchor,
                     std::chrono::steady_clock::time_point instant) noexcept {
    if (instant <= anchor) {
        return 0.0;
    }
    return std::chrono::duration<double>(instant - anchor).count();
}

} // namespace

std::string format_local_rfc3339(std::chrono::system_clock::time_point tp) {
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(tp.time_since_epoch());
    const std::time_t t = static_cast<std::time_t>(secs.count());

    const std::tm local_tm = local_tm_for(t);
    const std::tm utc_tm = utc_tm_for(t);

    const std::int64_t local_epoch =
        days_from_civil(local_tm.tm_year + 1900,
                        static_cast<unsigned>(local_tm.tm_mon + 1),
                        static_cast<unsigned>(local_tm.tm_mday)) *
            86400 +
        static_cast<std::int64_t>(local_tm.tm_hour) * 3600 +
        static_cast<std::int64_t>(local_tm.tm_min) * 60 +
        static_cast<std::int64_t>(local_tm.tm_sec);

    const std::int64_t utc_epoch =
        days_from_civil(utc_tm.tm_year + 1900,
                        static_cast<unsigned>(utc_tm.tm_mon + 1),
                        static_cast<unsigned>(utc_tm.tm_mday)) *
            86400 +
        static_cast<std::int64_t>(utc_tm.tm_hour) * 3600 +
        static_cast<std::int64_t>(utc_tm.tm_min) * 60 +
        static_cast<std::int64_t>(utc_tm.tm_sec);

    const std::int64_t offset_secs = local_epoch - utc_epoch;
    const char sign = (offset_secs >= 0) ? '+' : '-';
    const std::int64_t abs_off = (offset_secs >= 0) ? offset_secs : -offset_secs;
    const int off_h = static_cast<int>(abs_off / 3600);
    const int off_m = static_cast<int>((abs_off % 3600) / 60);

    char buf[64];
    std::snprintf(buf, sizeof(buf),
                  "%04d-%02d-%02dT%02d:%02d:%02d%c%02d:%02d",
                  local_tm.tm_year + 1900,
                  local_tm.tm_mon + 1,
                  local_tm.tm_mday,
                  local_tm.tm_hour,
                  local_tm.tm_min,
                  local_tm.tm_sec,
                  sign,
                  off_h,
                  off_m);
    return std::string(buf);
}

std::optional<std::chrono::system_clock::time_point> parse_rfc3339(std::string_view s) {
    // Minimum RFC3339 length: "YYYY-MM-DDTHH:MM:SSZ" = 20 chars
    if (s.size() < 20) return std::nullopt;

    std::size_t pos = 0;
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (!parse_uint_digits(s, pos, 4, year)) return std::nullopt;
    if (pos >= s.size() || s[pos] != '-') return std::nullopt;
    ++pos;
    if (!parse_uint_digits(s, pos, 2, month)) return std::nullopt;
    if (pos >= s.size() || s[pos] != '-') return std::nullopt;
    ++pos;
    if (!parse_uint_digits(s, pos, 2, day)) return std::nullopt;
    if (pos >= s.size() || (s[pos] != 'T' && s[pos] != 't' && s[pos] != ' ')) return std::nullopt;
    ++pos;
    if (!parse_uint_digits(s, pos, 2, hour)) return std::nullopt;
    if (pos >= s.size() || s[pos] != ':') return std::nullopt;
    ++pos;
    if (!parse_uint_digits(s, pos, 2, minute)) return std::nullopt;
    if (pos >= s.size() || s[pos] != ':') return std::nullopt;
    ++pos;
    if (!parse_uint_digits(s, pos, 2, second)) return std::nullopt;

    if (month < 1 || month > 12) return std::nullopt;
    if (day < 1 || static_cast<unsigned>(day) > days_in_month(year, static_cast<unsigned>(month))) {
        return std::nullopt;
    }
    if (hour < 0 || hour > 23) return std::nullopt;
    if (minute < 0 || minute > 59) return std::nullopt;
    if (second < 0 || second > 60) return std::nullopt;
    if (second == 60) second = 59; // clamp leap second

    std::chrono::nanoseconds subsec{0};
    if (pos < s.size() && (s[pos] == '.' || s[pos] == ',')) {
        ++pos;
        std::size_t frac_digits = 0;
        std::int64_t nanos = 0;
        while (pos < s.size() && is_digit_char(s[pos])) {
            if (frac_digits < 9) {
                nanos = nanos * 10 + (s[pos] - '0');
                ++frac_digits;
            }
            ++pos;
        }
        if (frac_digits == 0) return std::nullopt;
        while (frac_digits < 9) {
            nanos *= 10;
            ++frac_digits;
        }
        subsec = std::chrono::nanoseconds(nanos);
    }

    if (pos >= s.size()) return std::nullopt;
    std::int64_t offset_secs = 0;
    if (s[pos] == 'Z' || s[pos] == 'z') {
        ++pos;
    } else if (s[pos] == '+' || s[pos] == '-') {
        const int sign = (s[pos] == '+') ? 1 : -1;
        ++pos;
        int off_h = 0, off_m = 0;
        if (!parse_uint_digits(s, pos, 2, off_h)) return std::nullopt;
        if (pos < s.size() && s[pos] == ':') {
            ++pos;
        }
        if (!parse_uint_digits(s, pos, 2, off_m)) return std::nullopt;
        if (off_h > 23 || off_m > 59) return std::nullopt;
        offset_secs = sign * (static_cast<std::int64_t>(off_h) * 3600 + static_cast<std::int64_t>(off_m) * 60);
    } else {
        return std::nullopt;
    }

    if (pos != s.size()) return std::nullopt;

    const std::int64_t days = days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
    const std::int64_t epoch_secs =
        days * 86400 + static_cast<std::int64_t>(hour) * 3600 +
        static_cast<std::int64_t>(minute) * 60 + static_cast<std::int64_t>(second) - offset_secs;

    const auto dur = std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds(epoch_secs) + subsec);
    return std::chrono::system_clock::time_point(dur);
}

// ---------------------------------------------------------------------------
// TimePoint & process monotonic anchor
// ---------------------------------------------------------------------------

bool TimePoint::is_sane() const noexcept {
    return std::isfinite(elapsed_secs) && elapsed_secs >= 0.0;
}

std::chrono::steady_clock::time_point TimePoint::to_instant() const {
    const auto parsed_wall = parse_rfc3339(wall);
    const auto now_wall = std::chrono::system_clock::now();
    const auto now_steady = std::chrono::steady_clock::now();

    if (!parsed_wall.has_value()) {
        return now_steady;
    }
    // Future wall clock: clamp to zero age (current instant) instead of underflowing.
    if (*parsed_wall >= now_wall) {
        return now_steady;
    }
    const auto age = std::chrono::duration_cast<std::chrono::steady_clock::duration>(now_wall - *parsed_wall);
    if (age <= now_steady.time_since_epoch()) {
        return now_steady - age;
    }
    return now_steady;
}

TimePoint TimePoint::now() {
    const auto& anc = process_anchor();
    const auto instant = std::chrono::steady_clock::now();
    const auto wall = std::chrono::system_clock::now();
    const auto effective_wall = (wall < anc.wall) ? anc.wall : wall;
    return TimePoint{
        elapsed_since(anc.instant, instant),
        format_local_rfc3339(effective_wall),
    };
}

TimePoint TimePoint::from_instant(std::chrono::steady_clock::time_point instant) {
    return from_instant_with_wall(instant, std::chrono::system_clock::now());
}

TimePoint TimePoint::from_instant_with_wall(std::chrono::steady_clock::time_point instant,
                                            std::chrono::system_clock::time_point wall_tp) {
    const auto& anc = process_anchor();
    const auto effective_wall = (wall_tp < anc.wall) ? anc.wall : wall_tp;
    return TimePoint{
        elapsed_since(anc.instant, instant),
        format_local_rfc3339(effective_wall),
    };
}

std::pair<std::chrono::steady_clock::time_point, std::chrono::system_clock::time_point> time_anchor() {
    const auto& anc = process_anchor();
    return {anc.instant, anc.wall};
}

std::string anchor_wall() {
    return format_local_rfc3339(process_anchor().wall);
}

} // namespace marmel::session
