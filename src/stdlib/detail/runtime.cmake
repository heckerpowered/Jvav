set(runtime_namespace std.detail.native)

# Ordered private translation units. A public entry selects the group of
# its defining unit, plus any dependencies listed below.
runtime_group(scheduler async async_executor async_provider async_process async_reactor
    os/runtime/async_linux os/runtime/async_linux_arm64 os/runtime/async_linux_x86_64
    os/runtime/async_darwin os/runtime/async_windows)
runtime_group(manual coroutine thread)
runtime_group(weak bytes)
runtime_group(core object settlement)
runtime_group(concurrent object_concurrent)
runtime_group(core os/runtime/object_posix text)
file(GLOB variants CONFIGURE_DEPENDS RELATIVE "${CMAKE_CURRENT_LIST_DIR}" "${CMAKE_CURRENT_LIST_DIR}/variants/*.jvav")
list(TRANSFORM variants REPLACE "[.]jvav$" "")
runtime_group(variant ${variants})
runtime_group(core buffer crypto cpp)
runtime_group(exception exception)
runtime_group(message message os/runtime/message_darwin os/runtime/message_linux os/runtime/message_windows)
runtime_group(core file os/runtime/file_posix os/runtime/file_darwin os/runtime/file_linux os/runtime/file_windows)

# Manual frames share the scheduler. Only system_message also needs
# exception formatting. report_system_error can write its own message.
set(runtime_dependencies_manual scheduler)
set(runtime_dependencies_std.detail.native.system_message exception)
