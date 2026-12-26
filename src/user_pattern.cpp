#include "user_pattern.hpp"

#include <boost/regex.hpp>

#include <atomic>
#include <iostream>
#include <map>
#include <mutex>
#include <utility>

struct UserPattern::Regex {
    boost::regex compiled;
    /// For the one line on stderr; a file can have thousands of such texts.
    mutable std::atomic<bool> gave_up{false};
};

UserPattern::UserPattern(std::unique_ptr<const Regex> regex) : regex_(std::move(regex)) {}
UserPattern::~UserPattern() = default;

std::shared_ptr<const UserPattern> UserPattern::compile(const std::string& pattern,
                                                        Case sensitivity) {
    if (pattern.empty())
        return nullptr;
    // An invalid pattern is kept too, as null, so that it does not throw again
    // on every keystroke.  Not thread_local: MinGW's emulated TLS frees a
    // thread's storage before running its thread_local destructors.
    static std::mutex mutex;
    static std::map<std::pair<std::string, Case>, std::shared_ptr<const UserPattern>> cache;
    std::lock_guard<std::mutex> lock(mutex);
    const auto [entry, added] = cache.try_emplace({pattern, sensitivity});
    if (added) {
        boost::regex::flag_type flags = boost::regex::ECMAScript;
        if (sensitivity == Case::Insensitive)
            flags |= boost::regex::icase;
        try {
            auto regex = std::make_unique<Regex>();
            regex->compiled.assign(pattern, flags);
            entry->second.reset(new UserPattern(std::move(regex)));
        } catch (const boost::regex_error&) {
        }
    }
    return entry->second;
}

template <typename Match> UserPattern::Answer UserPattern::ask(const Match& matches) const {
    // boost's own defaults work per line: `.` crosses a line's end, and `^` and
    // `$` match at one.
    const auto kWholeText = boost::regex_constants::match_not_dot_newline |
                            boost::regex_constants::match_single_line;
    try {
        return matches(kWholeText) ? Answer::Yes : Answer::No;
    } catch (const boost::regex_error&) {
        if (!regex_->gave_up.exchange(true))
            std::cerr << "[lazyverilog] pattern takes too long to match: " + regex_->compiled.str() + "\n";
        return Answer::TooExpensive;
    }
}

UserPattern::Answer UserPattern::search(std::string_view text) const {
    return ask([&](auto flags) {
        return boost::regex_search(text.begin(), text.end(), regex_->compiled, flags);
    });
}

UserPattern::Answer UserPattern::match(std::string_view text) const {
    return ask([&](auto flags) {
        return boost::regex_match(text.begin(), text.end(), regex_->compiled, flags);
    });
}
