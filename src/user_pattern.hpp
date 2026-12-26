#pragma once

#include <memory>
#include <string>
#include <string_view>

/// A regular expression the user wrote in lazyverilog.toml, compiled.  Every
/// such pattern goes through here: it is matched against text of any length --
/// a comment, a name -- so the engine must not use the call stack per
/// character, which std::regex does in libstdc++ (3,000 blanks in a comment
/// overflowed a 512 KB stack).  boost::regex keeps its state on the heap.
///
/// ECMAScript syntax, as boost::regex reads it.  `.` stops at a line's end; `^`
/// and `$` are the ends of the text, not of a line.
class UserPattern {
  public:
    enum class Case { Sensitive, Insensitive };
    /// TooExpensive: the engine gave up on this text; whether it matches is
    /// not known, and the caller says what that means for it.  Said on stderr
    /// once for each pattern.
    enum class Answer { No, Yes, TooExpensive };

    /// @p pattern compiled, or null if it is empty or not valid.  Kept for the
    /// life of the process, so asking per request costs a lookup.
    static std::shared_ptr<const UserPattern> compile(const std::string& pattern,
                                                      Case sensitivity = Case::Sensitive);

    /// Whether it matches some part of @p text.
    Answer search(std::string_view text) const;
    /// Whether it matches the whole of @p text.
    Answer match(std::string_view text) const;

    ~UserPattern();
    UserPattern(const UserPattern&) = delete;
    UserPattern& operator=(const UserPattern&) = delete;

  private:
    struct Regex;
    template <typename Match> Answer ask(const Match& matches) const;
    explicit UserPattern(std::unique_ptr<const Regex> regex);
    std::unique_ptr<const Regex> regex_;
};
