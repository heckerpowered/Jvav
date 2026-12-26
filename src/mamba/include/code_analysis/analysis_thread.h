#pragma once

#include <functional>
#include <thread>
#ifdef __APPLE__
#include <pthread.h>
#include <system_error>
#include <utility>
#endif

namespace mamba {
#ifdef __APPLE__
    // Darwin's default worker stack can run out during nested Mamba
    // memory analysis. Give compiler workers a main-sized stack
    // while retaining jthread's cooperative stop and join on scope exit.
    class analysis_thread {
        std::stop_source stop;
        std::function<void(std::stop_token)> task;
        pthread_t thread{};

    public:
        explicit analysis_thread(std::function<void(std::stop_token)> work) : task(std::move(work)) {
            pthread_attr_t attributes;
            if (const int error = pthread_attr_init(&attributes)) throw std::system_error(error, std::generic_category(), "pthread_attr_init");
            int error = pthread_attr_setstacksize(&attributes, 8 * 1024 * 1024);
            if (!error) {
                error = pthread_create(&thread, &attributes, [](void* data) -> void* {
                    auto& self = *static_cast<analysis_thread*>(data);
                    self.task(self.stop.get_token());
                    return nullptr;
                }, this);
            }
            pthread_attr_destroy(&attributes);
            if (error) throw std::system_error(error, std::generic_category(), "starting analysis thread");
        }

        analysis_thread(const analysis_thread&) = delete;
        analysis_thread& operator=(const analysis_thread&) = delete;

        ~analysis_thread() {
            stop.request_stop();
            if (pthread_join(thread, nullptr)) std::terminate();
        }
    };
#else
    using analysis_thread = std::jthread;
#endif
} // namespace mamba
