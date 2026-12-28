#pragma once

#include "name_graph.hpp"

#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

/// Names a file writes where the parse did not look: switched off by an `ifdef,
/// or an argument of a macro that was not expanded or does not use it.
namespace names {

struct UnreadName {
    std::string_view name;
    size_t offset{0};
    int line{0}; ///< 1-based, as in Graph
    int col{0};
    /// Of the macro call it is an argument of, the innermost; and the backtick
    /// of the outermost.  Empty and npos outside a call.
    std::string_view macro;
    size_t argument{0};
    size_t call{std::string_view::npos};
    bool dotted{false}; ///< after a `.` or a `::`
    /// The macro whose own text can write the name, when this is the call of one.
    std::string writer;
};
/// Macros whose text writes a name, and whether only a default of a parameter does.
using Writers = std::unordered_map<std::string, bool>;

/// The identifiers of @p text @p graph has no declaration or use of at their
/// place, @p only that name if not empty.  Not those of comments, strings and
/// directives, nor the text of a `define.  With @p writers of the name @p only also
/// the calls of one that @p graph has no such name of.
std::vector<UnreadName> unread_names(std::string_view text, const Graph& graph,
                                     std::string_view only = {}, const Writers& writers = {});

/// The `define on line @p line of @p text, 1-based, with all lines it goes on for
/// and what stands before it blanked; empty if there is none.
std::string define_on(std::string_view text, int line);
/// The macros the text of a `define calls.
std::vector<std::string> macros_called(std::string_view text);

/// Calls @p f with every word of @p text that can be a name, also of comments and
/// strings; with an escaped one whole as well.
template <typename F> void each_word(std::string_view text, F&& f) {
    const auto is_word = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '$';
    };
    for (size_t at = 0; at < text.size();) {
        const auto start = at;
        if (text[at] == '\\') {
            while (++at < text.size() && text[at] > ' ')
                ;
            f(text.substr(start + 1, at - start - 1));
            at = start + 1;
        } else if (is_word(text[at])) {
            while (++at < text.size() && is_word(text[at]))
                ;
            if (text[start] < '0' || text[start] > '9')
                f(text.substr(start, at - start));
        } else {
            ++at;
        }
    }
}

/// Calls @p f with every design unit, class and type @p text can declare, some
/// other words, and the name of every file it `include`s.  Not with what a macro
/// declares.  To find a declaration without a parse of every file.
void may_declare(std::string_view text, const std::function<void(std::string_view)>& f);

/// A `define, as its text says.
struct DefineText {
    std::string_view name, body;
    std::vector<std::string_view> params;   ///< their names
    std::vector<std::string_view> defaults; ///< of those that have one
};
/// Calls @p f with every `define in @p text, whatever branch of a conditional or
/// comment it is in.
void each_define(std::string_view text, const std::function<void(const DefineText&)>& f);
/// Calls @p f with every word @p text, of the `define @p of, writes itself: not a
/// parameter, a comment or a string.  And with whether it is the call of a macro.
void each_written(std::string_view text, const DefineText& of,
                  const std::function<void(std::string_view, bool)>& f);
/// The words that the `define`s in @p text write, defaults included.  Sorted.
std::vector<std::string> macro_words(std::string_view text);
/// Calls @p f with what stands in the parentheses of every macro call in @p text,
/// those of a call in it included, and what a `define has there.
void each_call_text(std::string_view text, const std::function<void(std::string_view)>& f);
/// Whether a macro with this text can make one name of several words: with ``, or
/// where a macro's call and a word touch.
bool joins_words(std::string_view body);
/// Whether it can so make the call of a macro: `get_``k is `get_x.
bool joins_a_call(std::string_view body);
/// Whether @p name can be put together of words that @p has: of a word, whole.
bool made_of(std::string_view name, const std::function<bool(std::string_view)>& has);

/// Where a text names a macro.
struct MacroPlace {
    /// As written, without the backtick.  Of one that is put together, `made`,
    /// its parts with `` between them: `*` for what only the use of the macro around
    /// it tells.
    std::string_view name;
    size_t offset{0};
    bool defines{false};
    bool made{false};
};
/// Calls @p f with every place where @p text defines, calls, asks for (`ifdef) or
/// drops (`undef) a macro, in whatever branch of a conditional and in the text of a
/// `define.  @p f returns where to go on, or 0 for behind it.
void each_macro(std::string_view text, const std::function<size_t(const MacroPlace&)>& f);
/// Whether the compiler has @p word for itself behind a backtick.
bool is_directive(std::string_view word);
/// Whether the call @p made, see MacroPlace, can be one of @p name.  @p can_be tells
/// of a text whether it can stand for a `*`.
bool makes_macro(std::string_view made, std::string_view name,
                 const std::function<bool(std::string_view)>& can_be);

/// The line, 1-based, where @p text first calls the macro @p name, defines it or
/// asks for it (`ifdef), in whatever branch of a conditional; 0 if
/// nowhere.  From a `define of that name to its `undef the macro is its own.
int macro_written_on(std::string_view text, std::string_view name);

/// @p text written so that a parse reads more of it, line for line.
struct Rewritten {
    std::string text;
    /// Text put in before what follows on its line, to take off its columns.
    struct Inserted {
        int line{0}, col{0}, size{0};
    };
    std::vector<Inserted> inserted;
    /// Calls written as those of a system task, in `text`, for build().  None: the
    /// macros are expanded, and what they make of an argument is known.
    std::vector<CallText> calls;
};

/// Ways to write @p text that together read @p unread: with every branch of its
/// conditionals; with the calls as calls of a system task, for what is still not
/// read then; and with a call between the members of a class in a method.  Ask
/// until all are read.  @p graph: what the parse of @p text did read.
std::vector<Rewritten> readings(std::string_view text, const Graph& graph,
                                const std::vector<UnreadName>& unread);

} // namespace names
