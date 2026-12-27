#pragma once

#include "name_graph.hpp"

#include <functional>
#include <string>
#include <string_view>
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
};

/// The identifiers of @p text @p graph has no declaration or use of at their
/// place, @p only that name if not empty.  Not those of comments, strings and
/// directives, nor the text of a `define.
std::vector<UnreadName> unread_names(std::string_view text, const Graph& graph,
                                     std::string_view only = {});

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

/// Calls @p f with what each `` in @p body makes, `*` for what is not known: a
/// parameter, one of @p params, or another macro.  `uvm_``T``_imp` is `uvm_*_imp`.
void pasted_names(std::string_view body, const std::vector<std::string>& params,
                  const std::function<void(std::string)>& f);
/// That of every `define in @p text.
void pasted_names(std::string_view text, const std::function<void(std::string)>& f);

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
