"""Check calendar arithmetic and explicit zone transitions."""


def verify(run, reject):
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
