// Every thread of ours has the stack that deeply nested code needs.
#include "small_stack.hpp"
#include "thread.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>
#ifdef __linux__
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace {

/// Touches about @p bytes of stack, one frame per KB.
int use_stack(size_t bytes) {
    volatile char frame[1024];
    frame[0] = 1;
    return bytes <= sizeof(frame) ? frame[0] : use_stack(bytes - sizeof(frame)) + frame[0];
}

std::string without_comments(std::istream& in) {
    std::string out, line;
    while (std::getline(in, line))
        out += line.substr(0, line.find("//")) + "\n";
    return out;
}

} // namespace

TEST_CASE("thread: has its own stack size, whoever starts it", "[thread]") {
    std::atomic<int> deep{0};
    on_small_stack([&] {
        // Frames take more than what they hold, unoptimized ones above all.
        Thread thread([&] { deep = use_stack(Thread::kStackBytes / 2); });
        thread.join();
    });
    CHECK(deep > 0);
    CHECK(run_on_thread([] { return 7; }) == 7);
}

TEST_CASE("thread: joins, moves and detaches like std::thread", "[thread]") {
    Thread none;
    CHECK_FALSE(none.joinable());
    CHECK_THROWS_AS(none.join(), std::system_error);

    std::atomic<int> ran{0};
    std::vector<Thread> threads;
    for (int i = 0; i < 4; ++i)
        threads.emplace_back([&] { ++ran; });
    none = std::move(threads.back());
    CHECK_FALSE(threads.back().joinable());
    CHECK(none.joinable());
    threads.pop_back();
    for (auto& thread : threads)
        thread.join();
    none.join();
    CHECK(ran == 4);

    static std::atomic<bool> detached{false};
    Thread([] {
        detached = true;
        detached.notify_one();
    }).detach();
    detached.wait(false);
}

#ifdef __linux__
TEST_CASE("thread: a limit on address space costs it the size, not the thread", "[thread]") {
    // The size it falls back to is `ulimit -s`, which can be anything.
    pthread_attr_t usual, small;
    REQUIRE(pthread_getattr_default_np(&usual) == 0);
    REQUIRE(pthread_getattr_default_np(&small) == 0);
    REQUIRE(pthread_attr_setstacksize(&small, size_t{1024} * 1024) == 0);
    REQUIRE(pthread_setattr_default_np(&small) == 0);

    rlimit before{};
    REQUIRE(getrlimit(RLIMIT_AS, &before) == 0);
    // glibc gives out the stacks of ended threads again, and a detached one can end at
    // any time.  Each thread that got such a stack keeps it, until one has to ask for a
    // new one.
    std::vector<Thread> threads;
    std::atomic<bool> done{false};
    size_t stack = Thread::kStackBytes;
    std::string failure;
    while (failure.empty() && stack == Thread::kStackBytes && threads.size() < 16) {
        size_t pages = 0;
        std::ifstream("/proc/self/statm") >> pages;
        rlimit tight = before;
        tight.rlim_cur = pages * static_cast<size_t>(sysconf(_SC_PAGESIZE)) +
                         Thread::kStackBytes * 3 / 4;
        CHECK(setrlimit(RLIMIT_AS, &tight) == 0);
        std::atomic<bool> measured{false};
        stack = 0;
        try {
            threads.emplace_back([&] {
                pthread_attr_t attributes;
                if (pthread_getattr_np(pthread_self(), &attributes) == 0) {
                    pthread_attr_getstacksize(&attributes, &stack);
                    pthread_attr_destroy(&attributes);
                }
                measured = true;
                measured.notify_one();
                done.wait(false);
            });
            measured.wait(false);
        } catch (const std::system_error& e) {
            failure = e.what();
        }
        setrlimit(RLIMIT_AS, &before);
    }
    pthread_setattr_default_np(&usual);
    pthread_attr_destroy(&usual);
    pthread_attr_destroy(&small);
    done = true;
    done.notify_all();
    for (auto& thread : threads)
        thread.join();
    CHECK(failure == "");
    CHECK(stack > 0);
    CHECK(stack < Thread::kStackBytes);
}
#endif

// A thread started any other way has the stack its platform gives, and a deep
// file ends the server there.
TEST_CASE("invariant: every thread in src/ and tools/ is a Thread", "[thread][invariant]") {
    // `std::thread::hardware_concurrency()` starts none.
    const std::regex other(R"(\bstd\s*::\s*(jthread|async|thread)\b(?!\s*::)|\bpthread_create\b|)"
                           R"(\b_beginthread(ex)?\b|\bCreateThread\b)");
    const std::filesystem::path root = LAZYVERILOG_SOURCE_DIR;
    std::vector<std::string> found;
    size_t files = 0;
    for (const auto* dir : {"src", "tools"})
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root / dir)) {
            const auto extension = entry.path().extension();
            if (extension != ".cpp" && extension != ".hpp")
                continue;
            if (entry.path().filename() == "thread.cpp")
                continue;
            ++files;
            std::ifstream in(entry.path());
            const auto text = without_comments(in);
            if (std::regex_search(text, other))
                found.push_back(entry.path().filename().string());
            // The main thread of a tool has the system's stack as well.
            if (*dir == 't' && text.find("int main(") != std::string::npos &&
                text.find("run_on_thread(") == std::string::npos)
                found.push_back(entry.path().filename().string() + ": main()");
        }
    CHECK(files > 50);
    CHECK(found == std::vector<std::string>{});
}
