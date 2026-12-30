#include "client_watch.hpp"
#include "thread.hpp"

#ifdef _WIN32

void watch_client(int, std::function<void()>) {}

#else

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <thread>
#include <utility>

#include <unistd.h>

#ifdef __APPLE__
#include <libproc.h>
#include <sys/proc.h>
#else
#include <fstream>
#include <string>
#endif

namespace {

constexpr std::chrono::seconds kPoll{1};
/// For what is still to be written to the index cache; a shard that is cut off
/// leaves a temporary file, and its source is parsed again next time.
constexpr std::chrono::seconds kFinish{30};

struct ProcessInfo {
    pid_t parent{0};
    bool zombie{false}; // has ended, and nobody has asked for its exit status
};

/// All zero when it cannot be read.
ProcessInfo process_info(pid_t pid) {
#ifdef __APPLE__
    proc_bsdinfo info{};
    constexpr uint64_t kZombiesToo = 1;
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, kZombiesToo, &info, sizeof info) != static_cast<int>(sizeof info))
        return {};
    return {.parent = static_cast<pid_t>(info.pbi_ppid), .zombie = info.pbi_status == SZOMB};
#else
    // `pid (name) state ppid ...`; the name can hold blanks and parentheses.
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    std::getline(stat, line);
    const size_t name_end = line.rfind(')');
    if (name_end == std::string::npos || name_end + 4 >= line.size())
        return {};
    return {.parent = static_cast<pid_t>(std::strtol(line.c_str() + name_end + 4, nullptr, 10)),
            .zombie = line[name_end + 2] == 'Z'};
#endif
}

/// Whether this process descends from @p pid: started by it, or by a wrapper
/// that it started.
bool descends_from(pid_t pid) {
    for (pid_t up = getppid(); up > 1; up = process_info(up).parent)
        if (up == pid)
            return true;
    return false;
}

bool has_ended(pid_t pid) {
    return (kill(pid, 0) != 0 && errno == ESRCH) || process_info(pid).zombie;
}

} // namespace

void watch_client(int client_pid, std::function<void()> on_gone) {
    if (client_pid <= 1 || !descends_from(client_pid))
        return;
    // Detached: it outlasts whatever is stuck, and ends with the process.
    Thread([client = static_cast<pid_t>(client_pid), on_gone = std::move(on_gone)] {
        while (!has_ended(client))
            std::this_thread::sleep_for(kPoll);
        on_gone();
        std::this_thread::sleep_for(kFinish);
        std::_Exit(0);
    }).detach();
}

#endif
