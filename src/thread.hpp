#pragma once
// The only kind of thread this program starts: std::thread, which cannot be told
// a stack size, with a stack of the size it needs.
//
// The parser, the index, the name graph, the features and slang's elaboration
// all recurse into nested code, so the nesting of a file is the depth of the
// stack that reads it.  What a thread gets by default is not ours to count on:
// 512 KB on macOS, 1 MB on Windows, `ulimit -s` elsewhere.
//
// Bytes per level, x64, gcc -O3 (parse / index / elaboration, the most a
// construct of each kind takes):
//
//   nested generate case      1136 /  96 /  784
//   nested constraint         1216 /   - /  448
//   nested function call      1232 / 240 /    -
//   nested statement (case)    976 /  96 / 1584
//   nested select a[a[]]       688 / 144 / 2192
//   macro in a macro argument 3056 /   - /    -

#include <cstddef>
#include <functional>
#ifndef _WIN32
#include <pthread.h>
#endif

class Thread {
  public:
    /// Address space, not memory: a page costs nothing until it is touched.
    static constexpr size_t kStackBytes = size_t{32} * 1024 * 1024;

    Thread() = default;
    /// Runs @p work.  Throws std::system_error when no thread can be started.
    /// An exception that leaves @p work ends the program, as in std::thread.
    explicit Thread(std::function<void()> work);
    Thread(Thread&& other) noexcept;
    /// Neither these nor the destructor may meet a thread nobody joined or
    /// detached; it ends the program, as in std::thread.
    Thread& operator=(Thread&& other) noexcept;
    ~Thread();

    bool joinable() const { return joinable_; }
    void join();
    void detach();

  private:
#ifdef _WIN32
    using Handle = void*;
#else
    using Handle = pthread_t;
#endif
    Handle handle_{};
    bool joinable_ = false;
};

/// For the main() of a program that reads trees: @p work on a Thread, and what
/// it returns.  The stack of the main thread is the system's choice too.
int run_on_thread(const std::function<int()>& work);
