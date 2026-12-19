#include <jvav/stream.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef HANDLE native_handle;
#else
#include <errno.h>
#include <unistd.h>
typedef int native_handle;
#endif

// The stream is the first member so the callback can recover its OS handle.
// Standard handles are borrowed from the process and are never closed here.
typedef struct {
    jvav_stream stream;
    native_handle handle;
} system_stream;

static intptr_t read_input(jvav_stream* stream, uint8_t* data, size_t count) {
    native_handle handle = ((system_stream*)stream)->handle;
#ifdef _WIN32
    DWORD received = 0;
    DWORD size = count > MAXDWORD ? MAXDWORD : (DWORD)count;
    if (ReadFile(handle, data, size, &received, NULL)) return received;
    const DWORD error = GetLastError();
    if (error == ERROR_MORE_DATA && received) return received;
    return error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF ? 0 : -1;
#else
    ssize_t received;
    do {
        received = read(handle, data, count);
    } while (received < 0 && errno == EINTR);
    return received;
#endif
}

static size_t write_output(jvav_stream* stream, const uint8_t* data, size_t count) {
    native_handle handle = ((system_stream*)stream)->handle;
#ifdef _WIN32
    DWORD sent = 0;
    DWORD size = count > MAXDWORD ? MAXDWORD : (DWORD)count;
    if (!WriteFile(handle, data, size, &sent, NULL)) return 0;
    return sent;
#else
    ssize_t sent;
    do {
        sent = write(handle, data, count);
    } while (sent < 0 && errno == EINTR);
    return sent < 0 ? 0 : (size_t)sent;
#endif
}

static uint8_t input_bytes[4096];
static uint8_t output_bytes[4096];
static system_stream input = {
    .stream = { .buffer = input_bytes, .capacity = sizeof input_bytes, .read = read_input },
#ifndef _WIN32
    .handle = STDIN_FILENO
#endif
};
static system_stream output = {
    .stream = { .buffer = output_bytes, .capacity = sizeof output_bytes, .line_buffered = true, .write = write_output },
#ifndef _WIN32
    .handle = STDOUT_FILENO
#endif
};
static system_stream errors = {
    .stream = { .write = write_output },
#ifndef _WIN32
    .handle = STDERR_FILENO
#endif
};

#ifdef _WIN32
static INIT_ONCE initialized = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK acquire_handles(PINIT_ONCE once, PVOID parameter, PVOID* context) {
    (void)once;
    (void)parameter;
    (void)context;
    input.handle = GetStdHandle(STD_INPUT_HANDLE);
    output.handle = GetStdHandle(STD_OUTPUT_HANDLE);
    errors.handle = GetStdHandle(STD_ERROR_HANDLE);
    if (!input.handle || input.handle == INVALID_HANDLE_VALUE) input.stream.read = NULL;
    if (!output.handle || output.handle == INVALID_HANDLE_VALUE) output.stream.write = NULL;
    if (!errors.handle || errors.handle == INVALID_HANDLE_VALUE) errors.stream.write = NULL;
    return TRUE;
}
#endif

static jvav_stream* acquire(system_stream* channel) {
#ifdef _WIN32
    InitOnceExecuteOnce(&initialized, acquire_handles, NULL, NULL);
#endif
    return &channel->stream;
}

jvav_stream* jvav_sys_standard_input(void) { return acquire(&input); }
jvav_stream* jvav_sys_standard_output(void) { return acquire(&output); }
jvav_stream* jvav_sys_standard_error(void) { return acquire(&errors); }
