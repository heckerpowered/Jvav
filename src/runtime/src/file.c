#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "object.h"
#include <limits.h>

// Keep in sync with file.map and file_status_error in std.io.file.
enum { load_automatic = 0, load_on_demand = 1, load_preload = 2 };
enum file_status {
    file_ok = 0, file_invalid_path = 1, file_not_found = 2, file_access_denied = 3,
    file_not_regular = 4, file_too_large = 5, file_mapping_failed = 6, file_open_failed = 7,
    file_already_exists = 8
};

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static void request_preload(void* data, size_t length) {
#if _WIN32_WINNT >= 0x0602
    // Keep ordinary mappings usable on systems without PrefetchVirtualMemory.
    typedef BOOL (WINAPI *prefetch_fn)(HANDLE, ULONG_PTR, PWIN32_MEMORY_RANGE_ENTRY, ULONG);
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    if (!kernel) return;
    prefetch_fn prefetch = (prefetch_fn)GetProcAddress(kernel, "PrefetchVirtualMemory");
    WIN32_MEMORY_RANGE_ENTRY range = { data, length };
    if (prefetch) prefetch(GetCurrentProcess(), 1, &range, 0);
#else
    (void)data;
    (void)length;
#endif
}

static enum file_status open_error(DWORD error) {
    switch (error) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND: return file_not_found;
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS: return file_already_exists;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION: return file_access_denied;
        case ERROR_INVALID_NAME:
        case ERROR_FILENAME_EXCED_RANGE:
        case ERROR_BAD_PATHNAME: return file_invalid_path;
        case ERROR_FILE_TOO_LARGE: return file_too_large;
        default: return file_open_failed;
    }
}

static enum file_status map_handle(HANDLE file, int loading, uint8_t** data, size_t* length) {
    if (GetFileType(file) != FILE_TYPE_DISK) return file_not_regular;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(file, &size)) return open_error(GetLastError());
    if (size.QuadPart < 0 || (uint64_t)size.QuadPart > SIZE_MAX) return file_too_large;
    if (!size.QuadPart) return file_ok;

    HANDLE mapping = CreateFileMappingW(file, NULL, PAGE_WRITECOPY, 0, 0, NULL);
    if (!mapping) return file_mapping_failed;
    size_t bytes = (size_t)size.QuadPart;
    void* view = MapViewOfFile(mapping, FILE_MAP_COPY, 0, 0, bytes);
    CloseHandle(mapping);
    if (!view) return file_mapping_failed;
    if (loading == load_preload) request_preload(view, bytes);
    *data = view;
    *length = bytes;
    return file_ok;
}

static enum file_status map_path(const uint8_t* path, int loading, uint8_t** data, size_t* length) {
    WCHAR name[4096];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)path, -1, name, 4096))
        return file_invalid_path;
    HANDLE file = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return open_error(GetLastError());
    enum file_status status = map_handle(file, loading, data, length);
    CloseHandle(file);
    return status;
}

static void unmap_file(void* data, size_t length) {
    (void)length;
    if (!UnmapViewOfFile(data)) jvav_rt_abort();
}
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static enum file_status open_error(int error) {
    switch (error) {
        case ENOENT:
        case ENOTDIR: return file_not_found;
        case EEXIST: return file_already_exists;
        case EACCES:
        case EPERM: return file_access_denied;
        case ENAMETOOLONG: return file_invalid_path;
        case EOVERFLOW: return file_too_large;
        default: return file_open_failed;
    }
}

static enum file_status map_descriptor(int fd, int loading, uint8_t** data, size_t* length) {
    struct stat info;
    if (fstat(fd, &info) != 0) return open_error(errno);
    if (!S_ISREG(info.st_mode)) return file_not_regular;
    if (info.st_size < 0 || (uintmax_t)info.st_size > SIZE_MAX) return file_too_large;
    if (!info.st_size) return file_ok;

    size_t bytes = (size_t)info.st_size;
    int flags = MAP_PRIVATE;
#ifdef MAP_POPULATE
    if (loading != load_on_demand) flags |= MAP_POPULATE;
#endif
    void* view = mmap(NULL, bytes, PROT_READ | PROT_WRITE, flags, fd, 0);
    if (view == MAP_FAILED) return file_mapping_failed;
    if (!view) {
        munmap(view, bytes);
        return file_mapping_failed;
    }
#if !defined(MAP_POPULATE) && defined(MADV_WILLNEED)
    if (loading == load_preload) (void)madvise(view, bytes, MADV_WILLNEED);
#endif
    *data = view;
    *length = bytes;
    return file_ok;
}

static enum file_status map_path(const uint8_t* path, int loading, uint8_t** data, size_t* length) {
    // Reject FIFOs without waiting for a writer before fstat can run.
    int fd;
    do {
        fd = open((const char*)path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return open_error(errno);
    enum file_status status = map_descriptor(fd, loading, data, length);
    close(fd);
    return status;
}

static void unmap_file(void* data, size_t length) {
    if (munmap(data, length) != 0) jvav_rt_abort();
}
#endif

jvav_object* jvav_open_file_mapping(const uint8_t* path, int loading, uint8_t** data, size_t* length, int* status) {
    *data = NULL;
    *length = 0;
    *status = map_path(path, loading, data, length);
    if (*status || !*length) return NULL;
    return jvav_rt_own_region(*data, *length, unmap_file);
}

// The slot lives until the last owner disappears. An explicit close reports
// late errors and invalidates the same slot seen by the finalizer.
int jvav_close_output_file(uintptr_t* slot) {
    if (*slot == UINTPTR_MAX) return 0;
#ifdef _WIN32
    if (!CloseHandle((HANDLE)*slot)) return (int)GetLastError();
    *slot = UINTPTR_MAX;
    return 0;
#else
    int fd = (int)*slot;
    *slot = UINTPTR_MAX;
    // Retrying close after EINTR can close a reused descriptor.
    return close(fd) == 0 ? 0 : errno;
#endif
}

static void release_output_file(void* data, size_t length) {
    (void)length;
    jvav_object* slot = data;
    jvav_close_output_file((uintptr_t*)slot->bytes);
    jvav_rt_release(slot);
}

jvav_object* jvav_create_file(const uint8_t* path, uintptr_t** slot, int* status) {
    *slot = NULL;
#ifdef _WIN32
    WCHAR name[4096];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)path, -1, name, 4096)) {
        *status = file_invalid_path;
        return NULL;
    }
    HANDLE handle = CreateFileW(name, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE) {
        *status = open_error(GetLastError());
        return NULL;
    }
#else
    int handle;
    do {
        handle = open((const char*)path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    } while (handle < 0 && errno == EINTR);
    if (handle < 0) {
        *status = open_error(errno);
        return NULL;
    }
#endif
    jvav_object* storage = jvav_rt_allocate_object(1, sizeof(uintptr_t), 0);
    *slot = (uintptr_t*)storage->bytes;
    **slot = (uintptr_t)handle;
    *status = file_ok;
    return jvav_rt_own_region(storage, 0, release_output_file);
}

int jvav_write_file(const uintptr_t* slot, const uint8_t* data, size_t count, size_t* sent) {
    *sent = 0;
    if (*slot == UINTPTR_MAX) return -1;
    if (!count) return 0;
    if (count > INT_MAX) count = INT_MAX;
#ifdef _WIN32
    DWORD n = 0;
    if (!WriteFile((HANDLE)*slot, data, (DWORD)count, &n, NULL)) return (int)GetLastError();
#else
    ssize_t n;
    do {
        n = write((int)*slot, data, count);
    } while (n < 0 && errno == EINTR);
    if (n < 0) return errno;
#endif
    *sent = (size_t)n;
    return n ? 0 : -1;
}
