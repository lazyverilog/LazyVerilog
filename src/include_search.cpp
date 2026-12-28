#include "include_search.hpp"
#include "string_utils.hpp"
#include <filesystem>

static std::string uri_if_file(const std::filesystem::path& candidate) {
    std::error_code ec;
    return std::filesystem::is_regular_file(candidate, ec) ? uri_from_path(candidate)
                                                           : std::string{};
}

std::string IncludeSearch::find(const IncludeResolution& include) {
    // Windows throws on a spelling that does not convert; it names no file.
    std::filesystem::path spelling;
    try {
        spelling = include.spelling;
    } catch (const std::exception&) {
        return {};
    }
    if (spelling.is_absolute())
        return uri_if_file(spelling);
    // System includes search system directories only, and the parse path
    // configures none, so they resolve to nothing.
    if (include.is_system)
        return {};

    // Look up under the lock, search with it released, then record: held across
    // the search, one slow stat stands in front of every other thread's hit, and
    // on a shared filesystem that stat is a round trip.
    //
    // Two threads reaching the same spelling therefore both stat it.  That
    // is the trade cached_file_digest() already makes for the same reason:
    // duplicating the work is cheaper than either one waiting, and whichever
    // insert lands first is the answer both of them get.
    const auto memoized = [&](std::unordered_map<std::string, std::string>& memo,
                              const std::string& key, auto&& search) -> std::string {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (const auto it = memo.find(key); it != memo.end())
                return it->second;
        }
        std::string resolved = search();
        std::lock_guard<std::mutex> lock(mutex_);
        return memo.emplace(key, std::move(resolved)).first->second;
    };

    // The including file's own directory comes first.
    const auto from_directory =
        std::filesystem::path(path_from_file_uri(include.from_uri)).parent_path().string();
    if (!from_directory.empty()) {
        const auto local = memoized(by_directory_, from_directory + '\n' + include.spelling, [&] {
            return uri_if_file(std::filesystem::path(from_directory) / spelling);
        });
        if (!local.empty())
            return local;
    }

    // The including file's project decides the search path, so the memo has
    // to be keyed on it as well as the spelling.  Keyed on the spelling
    // alone, the first project to resolve `uvm_macros.svh` would answer for
    // every other project that spells it the same way and searches
    // somewhere else entirely.
    const auto& inputs = inputs_->for_uri(include.from_uri);
    return memoized(by_include_dir_, inputs.config_digest.hex() + '\n' + include.spelling, [&] {
        std::string resolved;
        for (const auto& directory : inputs.include_dir_paths) {
            resolved = uri_if_file(directory / spelling);
            if (!resolved.empty())
                break;
        }
        return resolved;
    });
}
