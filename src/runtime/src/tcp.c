#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET native_socket;
typedef int address_length;

// Each socket holds one Winsock reference. Accepted connections can outlive
// their listener, and the embedding application can hold its own references.
static int start_network(void) {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data);
}

static void stop_network(void) { WSACleanup(); }
static int socket_error(void) { return WSAGetLastError(); }
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int native_socket;
typedef socklen_t address_length;
#define INVALID_SOCKET (-1)

static int start_network(void) { return 0; }
static void stop_network(void) {}
static int socket_error(void) { return errno; }
#endif

// A consumed handle becomes UINTPTR_MAX even when the OS reports a late
// error. Retrying a POSIX close could release an unrelated, reused descriptor.
int jvav_tcp_close(uintptr_t* handle) {
    if (*handle == UINTPTR_MAX) return 0;
    int status = 0;
#ifdef _WIN32
    if (closesocket((SOCKET)*handle) != 0) {
        status = socket_error();
        if (status != WSAENOTSOCK) return status;
    }
#else
    if (close((int)*handle) != 0) status = errno;
#endif
    *handle = UINTPTR_MAX;
    stop_network();
    return status;
}

// Preserve the error that prevented publication, including across cleanup.
static int fail_socket(native_socket socket, int status) {
    if (socket == INVALID_SOCKET) {
        stop_network();
    } else {
        uintptr_t handle = (uintptr_t)socket;
        jvav_tcp_close(&handle);
    }
    return status;
}

static int prepare_socket(native_socket socket) {
#ifdef _WIN32
    if (!SetHandleInformation((HANDLE)socket, HANDLE_FLAG_INHERIT, 0)) return (int)GetLastError();
#elif defined(__linux__)
    // Both socket and accept4 set SOCK_CLOEXEC atomically.
    (void)socket;
#else
    if (fcntl(socket, F_SETFD, FD_CLOEXEC) < 0) return errno;
#endif
#ifdef SO_NOSIGPIPE
    const int enabled = 1;
    if (setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof enabled) != 0) return errno;
#endif
    return 0;
}

typedef union {
    struct sockaddr_in6 v6;
    struct sockaddr_in v4;
    struct sockaddr base;
} endpoint;

static int open_socket(const uint8_t* address, int port, endpoint* peer,
                       address_length* length, native_socket* result) {
    int status = start_network();
    if (status) return status;
    int family;
    if (inet_pton(AF_INET, (const char*)address, &peer->v4.sin_addr) == 1) {
        family = AF_INET;
        peer->v4.sin_family = AF_INET;
        peer->v4.sin_port = htons((uint16_t)port);
        *length = sizeof peer->v4;
#ifdef __APPLE__
        peer->v4.sin_len = sizeof peer->v4;
#endif
    } else if (inet_pton(AF_INET6, (const char*)address, &peer->v6.sin6_addr) == 1) {
        family = AF_INET6;
        peer->v6.sin6_family = AF_INET6;
        peer->v6.sin6_port = htons((uint16_t)port);
        *length = sizeof peer->v6;
#ifdef __APPLE__
        peer->v6.sin6_len = sizeof peer->v6;
#endif
    } else {
        stop_network();
        return -1;
    }
#if defined(_WIN32) && defined(WSA_FLAG_NO_HANDLE_INHERIT)
    native_socket fd = WSASocketW(family, SOCK_STREAM, IPPROTO_TCP, NULL, 0, WSA_FLAG_NO_HANDLE_INHERIT);
#elif defined(__linux__)
    native_socket fd = socket(family, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
#else
    native_socket fd = socket(family, SOCK_STREAM, IPPROTO_TCP);
#endif
    if (fd == INVALID_SOCKET) return fail_socket(fd, socket_error());
    status = prepare_socket(fd);
    if (status) return fail_socket(fd, status);
    *result = fd;
    return 0;
}

int jvav_tcp_connect(const uint8_t* address, int port, uintptr_t* handle) {
    endpoint peer = {0};
    address_length length;
    native_socket fd;
    int status = open_socket(address, port, &peer, &length, &fd);
    if (status) return status;
    // An interrupted connect can still be in progress. Discard that socket.
    if (connect(fd, &peer.base, length) != 0) return fail_socket(fd, socket_error());
    *handle = (uintptr_t)fd;
    return 0;
}

int jvav_tcp_listen(const uint8_t* address, int port, uintptr_t* handle, int* bound_port) {
    endpoint local = {0};
    address_length length;
    native_socket fd;
    int status = open_socket(address, port, &local, &length, &fd);
    if (status) return status;
    const int enabled = 1;
    if (local.base.sa_family == AF_INET6 &&
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&enabled, sizeof enabled) != 0)
        return fail_socket(fd, socket_error());
    if (bind(fd, &local.base, length) != 0 || listen(fd, SOMAXCONN) != 0 ||
        getsockname(fd, &local.base, &length) != 0)
        return fail_socket(fd, socket_error());
    *bound_port = ntohs(local.base.sa_family == AF_INET ? local.v4.sin_port : local.v6.sin6_port);
    *handle = (uintptr_t)fd;
    return 0;
}

int jvav_tcp_accept(uintptr_t listener, uintptr_t* handle) {
    int status = start_network();
    if (status) return status;
    native_socket fd;
#ifdef _WIN32
    fd = accept((SOCKET)listener, NULL, NULL);
#else
    do {
#ifdef __linux__
        fd = accept4((int)listener, NULL, NULL, SOCK_CLOEXEC);
#else
        fd = accept((int)listener, NULL, NULL);
#endif
    } while (fd < 0 && errno == EINTR);
#endif
    if (fd == INVALID_SOCKET) return fail_socket(fd, socket_error());
    status = prepare_socket(fd);
    if (status) return fail_socket(fd, status);
    *handle = (uintptr_t)fd;
    return 0;
}

int jvav_tcp_read(uintptr_t handle, uint8_t* data, size_t count, size_t* received) {
    if (count > INT_MAX) count = INT_MAX;
#ifdef _WIN32
    int n = recv((SOCKET)handle, (char*)data, (int)count, 0);
#else
    ssize_t n;
    do {
        n = recv((int)handle, data, count, 0);
    } while (n < 0 && errno == EINTR);
#endif
    if (n < 0) return socket_error();
    *received = (size_t)n;
    return 0;
}

int jvav_tcp_write(uintptr_t handle, const uint8_t* data, size_t count, size_t* sent) {
    if (count > INT_MAX) count = INT_MAX;
#ifdef _WIN32
    int n = send((SOCKET)handle, (const char*)data, (int)count, 0);
    if (n == 0 && count) return WSAECONNRESET;
#else
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    ssize_t n;
    do {
        n = send((int)handle, data, count, flags);
    } while (n < 0 && errno == EINTR);
    if (n == 0 && count) return EPIPE;
#endif
    if (n < 0) return socket_error();
    *sent = (size_t)n;
    return 0;
}

int jvav_tcp_shutdown_write(uintptr_t handle) {
#ifdef _WIN32
    if (shutdown((SOCKET)handle, SD_SEND) != 0) return socket_error();
#else
    if (shutdown((int)handle, SHUT_WR) != 0) return errno;
#endif
    return 0;
}
