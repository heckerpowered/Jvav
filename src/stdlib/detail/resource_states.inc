// Capability, prerequisite, diagnostic code, optional guard and localized messages.
// A dependent capability can be lost while its prerequisite remains available.
{"socket.open", "", "socket-closed", "is_open", msg::socket_closed, msg::socket_pending, msg::socket_event},
{"socket.writable", "socket.open", "socket-write-closed", "", msg::socket_write_closed, msg::socket_write_pending, msg::socket_event},
