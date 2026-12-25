"""Verify desktop environment round trips and path queries."""


def verify(run, reject):
    run(r"""
import std.system
import std.io.filesystem
fun main(): int {
    val key = "JVAV_TEST_ENVIRONMENT_3F87"
    if (environment.get(key) != null) return 1
    environment.set(key, "")
    if (environment.get(key)!! != "") return 2
    environment.set(key, "你好")
    if (environment.get(key)!! != "你好") return 3
    environment.remove(key)
    if (environment.get(key) != null) return 4
    if (environment.process_id == 0 || environment.processor_count == 0) return 5
    val home = environment.home_directory.text
    if (home.empty() || environment.current_directory.text.empty()) return 6
    if (environment.os_version.empty() || environment.executable_path.text.empty() || environment.machine_name.empty()) return 7
    try { environment.set("a=b", "1"); return 8 } catch (environment_error.invalid_name) {}
    if (environment.application_data_directory.text.empty() || environment.temp_directory.text.empty() || environment.user_name.empty()) return 9
    discard environment.arguments
    discard environment.os
    discard environment.architecture
    environment.set_exit_code(12)
    if (environment.exit_code != 12) return 10
    environment.set_exit_code(0)
    return environment.exit_code
}
""")
