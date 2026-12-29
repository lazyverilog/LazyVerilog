#pragma once

#include "name_graph.hpp"

#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/// Names a file writes where the parse did not look: switched off by an `ifdef,
/// or an argument of a macro that was not expanded or does not use it.
namespace names {

/// What stands for a `.*` among the words of a text: it uses a name without writing it.
inline const std::string kWildcard = ".*";

struct UnreadName {
    std::string_view name; ///< or kWildcard
    size_t offset{0};
    int line{0}; ///< 1-based, as in Graph
    int col{0};
    /// Of the macro call it is an argument of, the innermost; and the backtick
    /// of the outermost.  Empty and npos outside a call.
    std::string_view macro;
    size_t argument{0};
    size_t call{std::string_view::npos};
    bool dotted{false}; ///< after a `.` or a `::`
    bool wildcard{false}; ///< a `.*`, or what `writer` can write is one
    /// The macro whose own text can write the name, when this is the call of one; and
    /// what the file has where a name of elsewhere stands without a dot.
    std::string writer;
    bool key{false};      ///< it can stand as in `'{a: 1}`
    bool binds{false};    ///< a `bind`, or `task i.f();`: those of a module, an interface
    bool inherits{false}; ///< a class, a `with`, or `function void c::f();`: of a class
    /// It is no name but an `include` of a file with the name, whose text nobody read
    /// as a part of this one.  `dotted`: what is not told by where the `include` stands.
    bool includes{false};
    std::string file; ///< the uri of that file
};
/// What stands before a word in the text of a macro.
enum class Before : uint8_t {
    Other,
    Nothing, ///< of that text: what stands before the call does
    Key,     ///< the same, and `:` behind it, as in `'{a: 1}`
    Dot,     ///< or `::`, or a macro that can end with one
};
/// How the text of a macro writes a name.
struct Writes {
    Before before{Before::Other};
    int param{-1}; ///< only the default of this parameter does, when a call leaves it out
    bool wildcard{false}; ///< no name, but a `.*`
    bool operator==(const Writes&) const = default;
};
/// The macros whose text writes a name, or a `.*`.
using Writers = std::unordered_map<std::string, std::vector<Writes>>;

/// The identifiers of @p text, and each `.*`, that @p graph has no declaration or use of
/// at their place; @p only that name if not empty.  Not those of comments, strings and
/// directives, nor the text of a `define.
std::vector<UnreadName> unread_names(std::string_view text, const Graph& graph,
                                     std::string_view only = {});
/// Names, by their hash.
using Words = std::unordered_set<size_t>;
/// Those that can use @p name: it, each `.*`, and the calls of one of @p writers that
/// @p graph has no such name or `.*` of.  @p with_port: if given, the modules that can
/// have a port of that name; a `.*` counts where its statement has one of them, or
/// calls a macro, which can write one.
std::vector<UnreadName> unread_uses(std::string_view text, const Graph& graph,
                                    std::string_view name, const Writers& writers = {},
                                    const Words* with_port = nullptr);
/// By how an `include` is written, see includes_in(), the uri of what it finds, and
/// UnreadName::dotted.
struct IncludedFile {
    std::string file;
    bool dotted{false};
};
using Includes = std::map<std::string, IncludedFile>;
/// The places in @p text of @p wanted.
std::vector<UnreadName> unread_includes(std::string_view text, const Includes& wanted);
/// Keeps of @p places those in a branch that the parse of @p text, which read @p graph,
/// did not take.
void only_not_taken(std::string_view text, const Graph& graph, std::vector<UnreadName>& places);
/// The branches of the conditionals of a text, each in the one it stands in.  What two
/// conditionals ask is taken to be unrelated.
class Branches {
  public:
    explicit Branches(std::string_view text);
    /// Some places of the text, as the branches that no configuration takes without
    /// reading one of them.
    using Places = std::unordered_set<size_t>;
    void add(size_t offset, Places& places) const;
    /// Whether no configuration reads @p offset without one of @p places.
    bool taken_with(const Places& places, size_t offset) const;

  private:
    struct Branch {
        size_t start{0}, end{0};
        size_t in{0}; ///< the branch around its conditional
        size_t conditional{0};
    };
    size_t around(size_t offset) const;
    std::vector<Branch> branches_; ///< by their start; the first is the whole text
    /// The branches of each conditional; empty if it can take none of them.
    std::vector<std::vector<size_t>> one_of_;
};
/// Whether the offset @p at is in a module, an interface, a package or a program.
bool in_design_unit(std::string_view text, size_t at);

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
    std::vector<std::string_view> defaults; ///< of each, with its `=`; or empty
};
/// Calls @p f with every `define in @p text, whatever branch of a conditional or
/// comment it is in.
void each_define(std::string_view text, const std::function<void(const DefineText&)>& f);
/// Where a word stands in the text of a macro.
struct Stands {
    Before before{Before::Other};
    /// Or first in an argument of a call of this macro, whose text tells what stands
    /// before it; `before` is then of the call.
    std::string macro{};
    size_t argument{0};
};
/// A word the text of a `define writes itself: no parameter, comment or string.
struct Written {
    std::string word;
    bool call{false}; ///< of a macro
    Stands at;
    int param{-1};           ///< as in Writes
    std::vector<bool> given; ///< of a call: whether it gives its first, second ... argument
};
struct WrittenBy {
    std::vector<Written> words;
    std::vector<std::vector<Stands>> params; ///< where each is used
};
WrittenBy written_by(const DefineText& define);
/// @p text with its comments blanked, so that each_define() finds none in them.
std::string without_comments(std::string_view text);
/// The words in the `define`s in @p text, but for comments: all that written_by() can
/// find there, and its parameters and strings, which it tells apart.  Sorted.
std::vector<std::string> macro_words(std::string_view text);
/// The `include`s of @p text in whatever branch of a conditional, each as it is
/// written behind its opening delimiter, which stays: `"a.svh`, `<a.svh`; or the macro
/// that is its path, with the backtick.  Not those in the text of a macro.  Sorted;
/// one as often as it is there.
std::vector<std::string> includes_in(std::string_view text);
/// Calls @p f with the place of each of them, and with it.
void each_include(std::string_view text,
                  const std::function<void(size_t, std::string_view)>& f);
/// The path of one of includes_in() without what leads out of a directory.
std::string included_path(std::string_view spelling);
/// Whether the file at @p uri can be what an `include` of @p path, see included_path(), means.
bool is_included_as(std::string_view uri, std::string_view path);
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
    /// Whether it has every branch.  One that has not lacks what the others `include`.
    bool every_branch{false};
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
