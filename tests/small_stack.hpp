#pragma once
// Runs code with little stack, for a test that its call depth does not grow
// with the input: 512 KB, what macOS gives a thread.  On Windows, where there
// is no pthread, the calling thread and its 1 MB.
#include <catch2/catch_test_macros.hpp>
#include <functional>
#ifndef _WIN32
#include <pthread.h>
#endif

inline void on_small_stack(std::function<void()> work) {
#ifndef _WIN32
    pthread_attr_t small;
    REQUIRE(pthread_attr_init(&small) == 0);
    REQUIRE(pthread_attr_setstacksize(&small, 512 * 1024) == 0);
    pthread_t thread;
    REQUIRE(pthread_create(
                &thread, &small,
                [](void* arg) -> void* {
                    (*static_cast<std::function<void()>*>(arg))();
                    return nullptr;
                },
                &work) == 0);
    pthread_join(thread, nullptr);
    pthread_attr_destroy(&small);
#else
    work();
#endif
}
