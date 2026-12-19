#include "system.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

_Noreturn void jvav_rt_abort(void) {
    TerminateProcess(GetCurrentProcess(), 3);
    ExitProcess(3);
}

void* jvav_rt_map(size_t bytes) {
    void* address = VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!address) jvav_rt_abort();
    return address;
}

void jvav_rt_unmap(void* address, size_t bytes) {
    (void)bytes;
    if (!VirtualFree(address, 0, MEM_RELEASE)) jvav_rt_abort();
}
#else
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

_Noreturn void jvav_rt_abort(void) {
    kill(getpid(), SIGABRT);
    _exit(128 + SIGABRT);
}

void* jvav_rt_map(size_t bytes) {
    void* address = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (address == MAP_FAILED || !address) jvav_rt_abort();
    return address;
}

void jvav_rt_unmap(void* address, size_t bytes) {
    if (munmap(address, bytes) != 0) jvav_rt_abort();
}
#endif
