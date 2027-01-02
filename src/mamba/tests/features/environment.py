"""Verify desktop environment round trips and path queries."""

import json
import sys
import tempfile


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

    run("""
import std.system
import std.text
fun main(): int {
    val sizes = {127, 128, 129, 255, 256, 257, 1024}
    val prefix = "JVAV_TEST_ENVIRONMENT_BUF_"
    for (n in sizes) {
        val key = prefix + "x".repeat(n as usize - prefix.size())
        val data = "v".repeat(n as usize - 3) + "猫"
        environment.set(key, data)
        val kept = environment.get(key) ?: return 1
        environment.set(key, "")
        if (environment.get(key)!! != "" || kept != data) return 2
        environment.remove(key)
        if (environment.get(key) != null) return 3
    }
    return 0
}
""")

    run(r"""
import std.system
import std.io.filesystem

fun equivalent(p: path): bool {
    val again = path(p.text)
    return p.name == again.name && p.extension == again.extension && p.stem == again.stem && p.parent_text == again.parent_text
}

fun main(): int {
    val exe = environment.executable_path
    val temp = environment.temp_directory
    val current = environment.current_directory
    val home = environment.home_directory
    val app = environment.application_data_directory
    if (!equivalent(exe) || !equivalent(temp) || !equivalent(current) || !equivalent(home) || !equivalent(app)) return 1
    val full = path("parent.dir/路径/.a.b.c///")
    if (full.parent_text != "parent.dir/路径" || full.name != ".a.b.c" || full.stem != ".a.b" || full.extension != ".c") return 2
    val trailing = path("a.b/.c.d./")
    if (trailing.stem != ".c.d." || trailing.extension != "" || trailing.parent_text != "a.b") return 3
    val hidden = path("a.b/.名")
    if (hidden.stem != ".名" || hidden.extension != "") return 4
    if (path("a/...").extension != "" || path("a/..b").extension != ".b") return 5
    if (exe.text != environment.executable_path.text || current.text != environment.current_directory.text) return 6
    return 0
}
""")

    run(r"""
import std.io.filesystem
import std.text

fun main(): int {
    val base = path("目录.名")
    val joined = base / "图标.dark.png"
    if (joined.name != "图标.dark.png" || joined.stem != "图标.dark") return 1
    if (joined.parent_text != base.text || joined.extension != ".png") return 2
    if (joined.text.size() != base.text.size() + 1 + joined.name.size()) return 3
    if (joined.with_extension(".新").name != "图标.dark.新") return 4
    if (joined.with_name(".文件").stem != ".文件") return 5
    if ((path("路径///") / "a.").text != "路径///a.") return 6
    if ((base / "").text != base.text || (base / "/root").text != "/root") return 7
    if (path.join("", "文件.名").extension != ".名") return 8
    for (var n: usize = 1; n <= 65; n += 1) {
        val s = "a".repeat(n)
        val p = path(s) / s
        if (p.parent_text != s || p.name != s || p.text.size() != 2 * n + 1) return 9
    }
    return 0
}
""")

    run(r"""
import std.io.filesystem

fun main(): int {
    val archive = path("base///one.tar.gz")
    val trimmed = archive.with_extension("")
    if (trimmed.parent_text != "base" || trimmed.name != "one.tar" || trimmed.stem != "one" || trimmed.extension != ".tar") return 1
    val multi = archive.with_extension(".图标.new")
    if (multi.stem != "one.tar.图标" || multi.extension != ".new" || archive.name != "one.tar.gz") return 2
    val hidden = path("./x.img").with_name(".file")
    if (hidden.text != ".file" || hidden.stem != ".file" || hidden.extension != "" || hidden.parent_text != ".") return 3
    val tail = hidden.with_name("a.b.")
    if (tail.name != "a.b." || tail.stem != tail.name || tail.extension != "") return 4
    try {
        discard archive.with_name("bad/name")
        return 5
    } catch (path_error.invalid_component) {}
    try {
        discard hidden.with_extension(".a/b")
        return 6
    } catch (path_error.invalid_component) {}
    val long_name = "abc.abcdefghijklmnopqrstuvwx"
    val checked = archive.with_name(long_name)
    if (checked.stem != "abc" || checked.extension != ".abcdefghijklmnopqrstuvwx") return 9
    val wide = path("base/abcdefghij路径abcdefghijklmnopqrstuvw.xy")
    if (wide.parent_text != "base" || wide.extension != ".xy" || wide.stem != "abcdefghij路径abcdefghijklmnopqrstuvw") return 10
    try {
        discard archive.with_name("abcdefg\0abcdefghijklmnopqrstuvwx")
        return 11
    } catch (path_error.invalid_component) {}
    val share = path("//srv//old").with_name("new")
#if target.windows
    if (share.name != "" || share.parent_text != share.text || share.text != "//srv/new") return 7
    val drive = path("D:file").with_name("other.cpp")
    if (drive.text != "D:other.cpp" || drive.parent_text != "D:") return 8
#else
    if (share.name != "new" || share.parent_text != "//srv" || share.text != "//srv/new") return 7
#endif
    return 0
}
""")

    run(r"""
import std.system
import std.text
import std.io

fun main(): int {
    val core = format("JVAV_TMP_CHECK_", environment.process_id, "_")
    for (var n: usize = 0; n <= 136; n += 1) {
        val part = "X".repeat(n)
        val name = core + part
        if (environment.get(name) != null) return 1
        val value = part + "水🦊"
        environment.set(name, value)
        if (environment.get(name)!! != value) return 2
        val saved = environment.get(name)!!
        environment.set(name, "")
        if (saved != value || environment.get(name)!! != "") return 3
        environment.remove(name)
        if (environment.get(name) != null) return 4
        try { discard environment.get(part + "=Z"); return 5 } catch (environment_error.invalid_name) {}
        try { environment.set(part + "\0Z", "a"); return 6 } catch (environment_error.invalid_name) {}
        try { environment.remove(part + "=\0"); return 7 } catch (environment_error.invalid_name) {}
        try { environment.set(name, part + "\0"); return 8 } catch (environment_error.invalid_value) {}
        if (environment.get(name) != null) return 9
    }
    try { discard environment.get(""); return 10 } catch (environment_error.invalid_name) {}
    return 0
}
""")

    if sys.platform == "darwin":
        with tempfile.TemporaryDirectory() as directory:
            run(r"""
import std.system
import std.io.filesystem

#if target.darwin
import std.system.posix.unistd
import std.system.posix.sys.stat
import std.system.posix.stdio
import std.system.posix.fcntl
#endif

fun main(): int {
#if target.darwin
    unsafe { if (chdir(c%s) != 0) return 18 }
#endif
    val first = environment.current_directory
    if (!first.is_absolute()) return 1
#if target.darwin
    unsafe {
        if (mkdir(c"real", 448) != 0 || symlink(c"real", c"alias") != 0 || chdir(c"alias") != 0) return 2
        val original = environment.current_directory
        if (original.text != first.text + "/real") return 3
        if (rename(c"../real", c"../renamed") != 0) return 4
        if (environment.current_directory.text != first.text + "/renamed") return 5
        if (original.text != first.text + "/real") return 6
        if (mkdir(c"中文", 448) != 0 || chdir(c"中文") != 0) return 7
        if (environment.current_directory.text != first.text + "/renamed/中文") return 8
        if (chdir(c"../..") != 0 || environment.current_directory.text != first.text) return 9
        val parent = open(c".", 0)
        if (parent < 0) return 14
        if (mkdir(c"removed", 448) != 0 || chdir(c"removed") != 0) return 11
        if (rmdir(c"../removed") != 0) return 12
        try { discard environment.current_directory; return 13 } catch (environment_error.unavailable) {}
        // A new directory can reuse the old name while this process
        // still holds the removed one as its working directory.
        if (mkdirat(parent, c"removed", 448) != 0) return 15
        try { discard environment.current_directory; return 16 } catch (environment_error.unavailable) {}
        if (fchdir(parent) != 0 || close(parent) != 0 || environment.current_directory.text != first.text) return 17
        if (chdir(c"/") != 0 || environment.current_directory.text != "/") return 10
    }
#endif
    return 0
}
""" % json.dumps(directory, ensure_ascii=False))
