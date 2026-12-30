#include "thread.hpp"

#include <cerrno>
#include <exception>
#include <memory>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <process.h>
#endif

namespace {

using Work = std::function<void()>;

/// noexcept: what the work throws must not unwind into the system's code.
void run(void* arg) noexcept {
    const std::unique_ptr<Work> work(static_cast<Work*>(arg));
    (*work)();
}

#ifdef _WIN32

unsigned __stdcall entry(void* arg) {
    run(arg);
    return 0;
}

/// @p stack_bytes 0 is the default size.  0 or the error.
int start(void*& handle, size_t stack_bytes, Work* work) {
    // Without the flag the size is committed, which counts against the memory
    // of the machine; with it only address space is taken.
    const auto started = _beginthreadex(nullptr, static_cast<unsigned>(stack_bytes), entry, work,
                                        STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (started == 0)
        return errno;
    handle = reinterpret_cast<void*>(started);
    return 0;
}

#else

void* entry(void* arg) {
    run(arg);
    return nullptr;
}

/// @p stack_bytes 0 is the default size.  0 or the error.
int start(pthread_t& handle, size_t stack_bytes, Work* work) {
    pthread_attr_t attributes;
    if (const int error = pthread_attr_init(&attributes))
        return error;
    int error = stack_bytes ? pthread_attr_setstacksize(&attributes, stack_bytes) : 0;
    if (!error)
        error = pthread_create(&handle, &attributes, entry, work);
    pthread_attr_destroy(&attributes);
    return error;
}

#endif

} // namespace

Thread::Thread(Work work) {
    auto owned = std::make_unique<Work>(std::move(work));
    // Under a limit on address space (`ulimit -v`) the size may not be there.
    // A thread with the default stack still reads all real code.
    int error = start(handle_, kStackBytes, owned.get());
    if (error)
        error = start(handle_, 0, owned.get());
    if (error)
        throw std::system_error(error, std::generic_category(), "cannot start a thread");
    owned.release(); // the thread's now
    joinable_ = true;
}

Thread::Thread(Thread&& other) noexcept
    : handle_(other.handle_), joinable_(std::exchange(other.joinable_, false)) {}

Thread& Thread::operator=(Thread&& other) noexcept {
    if (joinable_)
        std::terminate();
    handle_ = other.handle_;
    joinable_ = std::exchange(other.joinable_, false);
    return *this;
}

Thread::~Thread() {
    if (joinable_)
        std::terminate();
}

void Thread::join() {
    if (!std::exchange(joinable_, false))
        throw std::system_error(std::make_error_code(std::errc::invalid_argument));
#ifdef _WIN32
    WaitForSingleObject(handle_, INFINITE);
    CloseHandle(handle_);
#else
    if (const int error = pthread_join(handle_, nullptr))
        throw std::system_error(error, std::generic_category(), "cannot join a thread");
#endif
}

void Thread::detach() {
    if (!std::exchange(joinable_, false))
        throw std::system_error(std::make_error_code(std::errc::invalid_argument));
#ifdef _WIN32
    CloseHandle(handle_);
#else
    pthread_detach(handle_);
#endif
}

int run_on_thread(const std::function<int()>& work) {
    int result = 0;
    Thread thread([&] { result = work(); });
    thread.join();
    return result;
}
