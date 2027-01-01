// Rules about our own source that no compiler we build with checks.
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <istream>
#include <regex>
#include <string>
#include <vector>

namespace {

std::string without_comments(std::istream& in) {
    std::string out, line;
    while (std::getline(in, line))
        out += line.substr(0, line.find("//")) + "\n";
    return out;
}

/// Calls @p look with the directory, path and text of every C++ file below @p dirs.
size_t each_source(std::initializer_list<const char*> dirs,
                   const std::function<void(const std::string&, const std::filesystem::path&, const std::string&)>& look) {
    const std::filesystem::path root = LAZYVERILOG_SOURCE_DIR;
    size_t files = 0;
    const auto read = [&](const char* dir, const std::filesystem::directory_entry& entry) {
        const auto extension = entry.path().extension();
        if (extension != ".cpp" && extension != ".hpp")
            return;
        ++files;
        std::ifstream in(entry.path());
        look(dir, entry.path(), without_comments(in));
    };
    for (const auto* dir : dirs)
        if (std::string(dir) == "tests") // below it stand whole designs
            for (const auto& entry : std::filesystem::directory_iterator(root / dir))
                read(dir, entry);
        else
            for (const auto& entry : std::filesystem::recursive_directory_iterator(root / dir))
                read(dir, entry);
    return files;
}

} // namespace

// A thread started any other way has the stack its platform gives, and a deep
// file ends the server there.
TEST_CASE("invariant: every thread in src/ and tools/ is a Thread", "[thread][invariant]") {
    // `std::thread::hardware_concurrency()` starts none.
    const std::regex other(R"(\bstd\s*::\s*(jthread|async|thread)\b(?!\s*::)|\bpthread_create\b|)"
                           R"(\b_beginthread(ex)?\b|\bCreateThread\b)");
    std::vector<std::string> found;
    const auto files = each_source({"src", "tools"}, [&](const std::string& dir, const std::filesystem::path& path,
                                                         const std::string& text) {
        if (path.filename() == "thread.cpp")
            return;
        if (std::regex_search(text, other))
            found.push_back(path.filename().string());
        // The main thread of a tool has the system's stack as well.
        if (dir == "tools" && text.find("int main(") != std::string::npos &&
            text.find("run_on_thread(") == std::string::npos)
            found.push_back(path.filename().string() + ": main()");
    });
    CHECK(files > 50);
    CHECK(found == std::vector<std::string>{});
}

// `for (auto& x : *snapshot())` reads freed memory: the pointer the call returned
// is gone before the first round, and with it, when no one else holds it, what it
// pointed to.  (C++23 keeps it; we build as C++20.)
TEST_CASE("invariant: a loop holds the snapshot it reads", "[invariant]") {
    const std::regex temporary(R"(\bfor\s*\([^;{}]*[^:]:\s*(\*[\w.>:-]*\(|[\w.>:-]+\([^;{}]*\)->)[^\n]*)");
    std::vector<std::string> found;
    const auto files = each_source({"src", "tools", "tests"}, [&](const std::string&, const std::filesystem::path& path,
                                                                  const std::string& text) {
        size_t begin = 0;
        for (size_t end = 0; begin < text.size(); begin = end + 1) { // a line at a time: std::regex recurses
            end = std::min(text.find('\n', begin), text.size());
            const auto line = text.substr(begin, end - begin);
            if (line.find("for (") != std::string::npos && line.find("R\"(") == std::string::npos &&
                std::regex_search(line, temporary))
                found.push_back(path.filename().string() + ": " + line);
        }
    });
    CHECK(files > 50);
    CHECK(found == std::vector<std::string>{});
}
