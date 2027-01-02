"""Check calendar arithmetic and explicit zone transitions."""


def verify(run, reject):
    run(r"""
import std.time

fun main(): int {
    val leap = calendar_date(2000, 2, 29)
    for (var y = -1999; y < 8000; y += 1) {
        val shifted = leap + y.years
        val year = 2000 + y
        val last = year % 400 == 0 || (year % 4 == 0 && year % 100 != 0) ? 29 : 28
        if (shifted.year != year || shifted.month != 2 || shifted.day != last) return 1
    }
    val same = leap + 0.months
    if (same.year != 2000 || same.month != 2 || same.day != 29) return 2
    val crossed = calendar_date(2000, 3, 31) + calendar_period(-1, 1)
    if (crossed.year != 2000 || crossed.month != 3 || crossed.day != 1) return 3
    try { discard leap + (-2000).years; return 4 } catch (time_error.overflow) {}
    try { discard leap + 8000.years; return 5 } catch (time_error.overflow) {}
    try { discard leap + months(int64.max_value); return 6 } catch (time_error.overflow) {}
    try { discard leap + months(int64.min_value); return 7 } catch (time_error.overflow) {}
    return 0
}
""")

    run(r"""
import std.time

fun main(): int {
    if ((calendar_date(2024, 1, 31) + 1.months).day != 29) return 1
    if ((calendar_date(2024, 2, 29) + 1.years).day != 28) return 2
    val epoch = timestamp.from_unix_seconds(-1, 123)
    val before = offset_date_time.from_timestamp(epoch, utc_offset(0))
    if (before.local.time.second != 59 || before.to_timestamp() != epoch) return 3
    val zone = time_zone("example", utc_offset(0))
    zone.transition(timestamp.from_unix_seconds(0), utc_offset(3600))
    zone.transition(timestamp.from_unix_seconds(86400), utc_offset(0))
    val start = zoned_date_time(timestamp.from_unix_seconds(-604800 + 7200), zone)
    if ((start + 1.weeks).local.time.hour != 3 || (start + 1.calendar_weeks).local.time.hour != 2) return 4
    try { discard zone.resolve(date_time(calendar_date(1970, 1, 1), clock_time(0, 15))); return 5 } catch (calendar_error.skipped_time) {}
    try { discard zone.resolve(date_time(calendar_date(1970, 1, 2), clock_time(0, 15))); return 6 } catch (calendar_error.repeated_time) {}
    return 0
}
""")
    run(r"""
import std.time

fun main(): int {
    val first = calendar_date(1, 1, 1)
    val last = calendar_date(9999, 12, 31)
    if (first.unix_days != -719162 || last.unix_days != 2932896) return 1
    if (calendar_date(1970, 1, 1).unix_days != 0) return 2
    // Compare a full Gregorian cycle with an independent month-by-month counter.
    var days = -719162
    for (var y = 1; y <= 400; y += 1) {
        val leap = y % 400 == 0 || (y % 4 == 0 && y % 100 != 0)
        for (var m = 1; m <= 12; m += 1) {
            val length = m == 2 ? (leap ? 29 : 28) : m == 4 || m == 6 || m == 9 || m == 11 ? 30 : 31
            for (var d = 1; d <= length; d += 1) {
                val date = calendar_date.from_unix_days(days)
                if (date.year != y || date.month != m || date.day != d || date.unix_days != days) return 3
                days += 1
            }
        }
    }
    val clipped = calendar_date(2000, 3, 31) + calendar_period(-1, 1)
    if (clipped.year != 2000 || clipped.month != 3 || clipped.day != 1) return 4
    try { discard first + calendar_days(-1); return 5 } catch (time_error.overflow) {}
    try { discard last + calendar_days(1); return 6 } catch (time_error.overflow) {}
    try { discard last + months(int64.max_value); return 7 } catch (time_error.overflow) {}
    try { discard first + months(int64.min_value); return 8 } catch (time_error.overflow) {}
    val west = utc_offset(-64800)
    val east = utc_offset(64800)
    val start = timestamp.from_unix_seconds(-62135596800, 1)
    val end = timestamp.from_unix_seconds(253402300799, 999999999)
    if (offset_date_time.from_timestamp(start + 18.hours, west).to_timestamp() != start + 18.hours) return 9
    if (offset_date_time.from_timestamp(end - 18.hours, east).to_timestamp() != end - 18.hours) return 10
    try { discard offset_date_time.from_timestamp(timestamp.from_unix_seconds(int64.max_value), east); return 11 } catch (time_error.overflow) {}
    try { discard offset_date_time.from_timestamp(timestamp.from_unix_seconds(int64.min_value), west); return 12 } catch (time_error.overflow) {}
    val zone = time_zone("edge", east)
    zone.transition(timestamp.from_unix_seconds(-64800, 5), utc_offset(1))
    zone.transition(timestamp.from_unix_seconds(0, 1), utc_offset(0))
    zone.transition(timestamp.from_unix_seconds(64800, 5), west)
    if (zone.offset_at(timestamp.from_unix_seconds(-64800, 4)).seconds != 64800) return 13
    if (zone.offset_at(timestamp.from_unix_seconds(-64800, 5)).seconds != 1) return 14
    if (zone.offset_at(timestamp.from_unix_seconds(64800, 5)).seconds != -64800) return 15
    try { discard zone.resolve(date_time(calendar_date(1970, 1, 1), clock_time(0, 0, 0, 5))); return 16 } catch (calendar_error.repeated_time) {}
    val boundary = time_zone("limit", east)
    boundary.transition(timestamp.from_unix_seconds(-64800, 5), west)
    val at = date_time(calendar_date(1970, 1, 1), clock_time(0, 0, 0, 5))
    if (boundary.resolve(at) != timestamp.from_unix_seconds(64800, 5)) return 17
    val far = time_zone("right", utc_offset(0))
    far.transition(timestamp.from_unix_seconds(64800, 5), west)
    try { discard far.resolve(at); return 18 } catch (calendar_error.repeated_time) {}
    if (far.resolve(date_time(calendar_date(1970, 1, 1), clock_time(0, 0, 0, 4))) != timestamp.from_unix_seconds(0, 4)) return 19
    return 0
}
""")

    run(r"""
import std.time

fun main(): int {
    val zone = time_zone("subsecond", utc_offset(-1))
    for (var n = 0; n <= 67; n += 1) {
        for (var ns = 0; ns <= 2 * n + 1; ns += 1) {
            val active = ns < 2 ? -1 : ns / 2 - 1
            if (zone.offset_at(timestamp.from_unix_seconds(42, ns)).seconds != active) return 1
        }
        if (zone.offset_at(timestamp.from_unix_seconds(41, 999999999)).seconds != -1) return 2
        if (zone.offset_at(timestamp.from_unix_seconds(43)).seconds != n - 1) return 3
        zone.transition(timestamp.from_unix_seconds(42, 2 * n + 2), utc_offset(n))
    }
    val leap = calendar_date(2400, 2, 29) + 0.calendar_days
    if (leap.year != 2400 || leap.month != 2 || leap.day != 29) return 4
    if ((calendar_date(9999, 12, 31) + 0.calendar_days).unix_days != 2932896) return 5
    return 0
}
""")

    run(r"""
import std.time

fun leap(y: int): bool = y % 4 == 0 && (y % 100 != 0 || y % 400 == 0)

fun main(): int {
    val base = calendar_date(2000, 2, 29)
    var first = -719162
    for (var year = 1; year <= 9999; year += 1) {
        val shifted = base + (year - 2000).years
        if (shifted.year != year || shifted.month != 2 || shifted.day != (leap(year) ? 29 : 28)) return 1
        for (var m = 1; m <= 12; m += 1) {
            val n = m == 2 ? (leap(year) ? 29 : 28) : (m == 4 || m == 6 || m == 9 || m == 11 ? 30 : 31)
            val last = calendar_date(year, m, n)
            if (last.unix_days != first + n - 1) return 2
            val same = calendar_date.from_unix_days(last.unix_days)
            if (same.year != year || same.month != m || same.day != n) return 3
            if ((last + 0.calendar_days).unix_days != last.unix_days) return 4
            if (year == 1 || year == 1900 || year == 2000 || year == 2100 || year == 9999) {
                try { discard calendar_date(year, m, n + 1); return 5 } catch (calendar_error.invalid_date) {}
            }
            first += n
        }
    }
    if (first != 2932897) return 6
    try { discard calendar_date(1, 1, 1) + (-1).calendar_days; return 7 } catch (time_error.overflow) {}
    try { discard calendar_date(9999, 12, 31) + 1.months; return 8 } catch (time_error.overflow) {}
    return 0
}
""")

    run(r"""
import std.time

fun main(): int {
    val epoch = calendar_date(1970, 1, 1)
    val ys: int[9] = {1, 4, 100, 400, 1600, 1900, 1970, 2000, 9999}
    for (y in ys) {
        val date = calendar_date(y, 3, 1)
        val leap = y % 400 == 0 || (y % 4 == 0 && y % 100 != 0)
        val before = date + (-1).calendar_days
        if (before.year != y || before.month != 2 || before.day != (leap ? 29 : 28)) return 1
        val delta = date.unix_days
        val shifted = epoch + (delta / 7).calendar_weeks + (delta % 7).calendar_days
        if (shifted.year != y || shifted.month != 3 || shifted.day != 1 || shifted.unix_days != delta) return 2
    }
    if ((epoch + (-719162).calendar_days).unix_days != -719162) return 3
    if ((epoch + 2932896.calendar_days).unix_days != 2932896) return 4
    try { discard calendar_date.from_unix_days(int64.min_value); return 5 } catch (time_error.overflow) {}
    try { discard calendar_date.from_unix_days(int64.max_value); return 6 } catch (time_error.overflow) {}
    return 0
}
""")

    run(r"""
import std.time

fun round_trip(day: int, step: int): int {
    val date = calendar_date.from_unix_days(day)
    return (date + step.calendar_days + (-step).calendar_days).unix_days
}

fun main(): int {
    // An intermediate result can overflow even if the final sum would fit.
    try { discard round_trip(2932896, 1); return 1 } catch (time_error.overflow) {}
    try { discard round_trip(-719162, -1); return 2 } catch (time_error.overflow) {}
    if (round_trip(2932896, -3652058) != 2932896) return 3
    if (round_trip(-719162, 3652058) != -719162) return 4
    var result = calendar_date(1999, 12, 31)
    val original = result.unix_days
    for (var i = 1; i <= 1200; i += 1) {
        result = result + 1.calendar_days
        if (result.unix_days != original + i) return 5
        if (i == 60 && (result.month != 2 || result.day != 29)) return 6
    }
    val changed = result + (-1200).calendar_days + 2.months + 1.calendar_days
    if (changed.year != 2000 || changed.month != 3 || changed.day != 1) return 7
    return 0
}
""")

    run(r"""
import std.time

fun main(): int {
    val zone = time_zone("fractional", utc_offset(-60))
    val epoch = timestamp.from_unix_seconds(0)
    if (zone.offset_at(epoch).seconds != -60) return 1
    zone.transition(timestamp.from_unix_seconds(-2, 1), utc_offset(1))
    zone.transition(timestamp.from_unix_seconds(-1, 999999999), utc_offset(2))
    for (var i = 1; i <= 31; i += 1) {
        zone.transition(timestamp.from_unix_seconds(0, 3 * i), utc_offset(i + 2))
        for (var ns = 0; ns <= 100; ns += 1) {
            val n = ns / 3
            val expected = 2 + (n < i ? n : i)
            if (zone.offset_at(timestamp.from_unix_seconds(0, ns)).seconds != expected) return 2
        }
        if (zone.offset_at(timestamp.from_unix_seconds(-2)).seconds != -60) return 3
        if (zone.offset_at(timestamp.from_unix_seconds(-2, 1)).seconds != 1) return 4
        if (zone.offset_at(timestamp.from_unix_seconds(-1, 999999998)).seconds != 1) return 5
        if (zone.offset_at(timestamp.from_unix_seconds(-1, 999999999)).seconds != 2) return 6
    }
    zone.transition(timestamp.from_unix_seconds(1, 5), utc_offset(-120))
    if (zone.offset_at(timestamp.from_unix_seconds(1, 4)).seconds != 33) return 7
    if (zone.offset_at(timestamp.from_unix_seconds(1, 5)).seconds != -120) return 8
    if (zone.offset_at(timestamp.from_unix_seconds(2)).seconds != -120) return 9
    try { zone.transition(timestamp.from_unix_seconds(1, 5), utc_offset(10)); return 10 } catch (calendar_error.invalid_transition) {}
    return 0
}
""")

    run(r"""
import std.time

fun main(): int {
    val start = calendar_date(2000, 2, 29)
    var sum: uint64 = 0
    var expected: uint64 = 0
    for (var i = 0; i < 512; i += 1) {
        val weeks = i % 53 - 26
        val days = i % 29 - 14
        val shifted = start + weeks.calendar_weeks + days.calendar_days
        val day = start.unix_days + weeks * 7 + days
        val other = calendar_date.from_unix_days(day)
        if (shifted.year != other.year || shifted.month != other.month || shifted.day != other.day) return 1
        sum += shifted.unix_days as uint64
        expected += day as uint64
    }
    if (sum != expected) return 2
    val last = calendar_date(9999, 12, 31)
    if ((last + calendar_period(-1, 31)).unix_days != last.unix_days) return 3
    try { discard last + calendar_period(-1, 32); return 4 } catch (time_error.overflow) {}
    try { discard start + calendar_days(int64.max_value); return 5 } catch (time_error.overflow) {}
    try { discard start + calendar_days(int64.min_value); return 6 } catch (time_error.overflow) {}
    return 0
}
""")
