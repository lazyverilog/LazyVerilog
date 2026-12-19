// The formatter test corpus, shared by the invariant and CST oracle tests.
// See docs/dev/formatter-contracts.md.
#pragma once

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace lvtest {

namespace fs = std::filesystem;

inline fs::path find_repo_dir(const fs::path& relative) {
    auto dir = fs::current_path();
    while (true) {
        if (fs::exists(dir / relative))
            return dir / relative;
        if (!dir.has_parent_path() || dir == dir.parent_path())
            break;
        dir = dir.parent_path();
    }
    return relative;
}

struct CorpusFile {
    std::string name;
    std::string text;
    // From LAZYVERILOG_FORMAT_CORPUS, not the repo.
    bool external = false;
    // Where it was read from: its includes resolve against it.
    std::string path;
};

// Directories named in LAZYVERILOG_FORMAT_CORPUS (separated as PATH is: `;`
// on Windows, `:` elsewhere), walked recursively for .sv/.svh/.v files.  The
// nightly corpus job points it at the pinned external corpora
// (tests/rtl/corpora.lock); unset, only the corpus in the repo is read.
inline std::vector<fs::path> extra_corpus_files() {
    std::vector<fs::path> paths;
    const char* env = std::getenv("LAZYVERILOG_FORMAT_CORPUS");
    if (!env)
        return paths;
#ifdef _WIN32
    const char sep = ';';
#else
    const char sep = ':';
#endif
    std::string list = env;
    for (size_t pos = 0; pos <= list.size();) {
        size_t end = list.find(sep, pos);
        if (end == std::string::npos)
            end = list.size();
        const fs::path dir = list.substr(pos, end - pos);
        pos = end + 1;
        if (dir.empty() || !fs::is_directory(dir))
            continue;
        for (const auto& e : fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied)) {
            const auto ext = e.path().extension();
            if (e.is_regular_file() && (ext == ".sv" || ext == ".svh" || ext == ".v"))
                paths.push_back(e.path());
        }
    }
    std::sort(paths.begin(), paths.end());
    return paths;
}

// Whether the corpus holds files from LAZYVERILOG_FORMAT_CORPUS: tests that
// only fit the small repo corpus (per-option sweeps) skip them.
inline bool external_corpus() { return std::getenv("LAZYVERILOG_FORMAT_CORPUS") != nullptr; }

inline const std::vector<CorpusFile>& corpus() {
    static const std::vector<CorpusFile> files = [] {
        std::vector<CorpusFile> out;
        for (const auto& p : extra_corpus_files()) {
            std::ifstream in(p, std::ios::binary);
            out.push_back({p.string(),
                           std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()), true,
                           p.string()});
        }
        for (const char* dir : {"tests/fixtures/formatter_corpus", "tests/rtl/hpc60",
                                "tests/rtl/lazyverilog_formatter_corpus/rtl"}) {
            const fs::path root = find_repo_dir(dir);
            if (!fs::is_directory(root))
                continue;
            std::vector<fs::path> paths;
            for (const auto& e : fs::directory_iterator(root))
                if (e.is_regular_file() && (e.path().extension() == ".sv" || e.path().extension() == ".svh"))
                    paths.push_back(e.path());
            std::sort(paths.begin(), paths.end());
            for (const auto& p : paths) {
                std::ifstream in(p, std::ios::binary);
                out.push_back({p.filename().string(),
                               std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()), false,
                               p.string()});
            }
        }
        return out;
    }();
    return files;
}

} // namespace lvtest
