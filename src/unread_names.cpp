#include "unread_names.hpp"

#include "quiet_text.hpp"
#include "string_utils.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <iterator>
#include <optional>
#include <set>
#include <unordered_set>

#include <slang/parsing/LexerFacts.h>

namespace names {

namespace {

bool is_word(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$'; }

/// Past the logical line @p at is in: a backslash carries it on.
size_t past_line(std::string_view text, size_t at) {
    while (at < text.size()) {
        const auto end = text.find('\n', at);
        if (end == std::string_view::npos)
            return text.size();
        auto last = end;
        if (last > at && text[last - 1] == '\r')
            --last;
        if (last == at || text[last - 1] != '\\')
            return end;
        at = end + 1;
    }
    return at;
}

enum class Directive { None, If, Else, End, Name, Line, Define };

Directive directive(std::string_view word) {
    if (word == "ifdef" || word == "ifndef")
        return Directive::If;
    if (word == "elsif" || word == "else")
        return Directive::Else;
    if (word == "endif")
        return Directive::End;
    if (word == "undef")
        return Directive::Name;
    if (word == "define")
        return Directive::Define;
    static const std::unordered_set<std::string_view> lines{"include",
                                                            "timescale",
                                                            "default_nettype",
                                                            "pragma",
                                                            "line",
                                                            "begin_keywords",
                                                            "end_keywords",
                                                            "resetall",
                                                            "celldefine",
                                                            "endcelldefine",
                                                            "unconnected_drive",
                                                            "nounconnected_drive",
                                                            "undefineall",
                                                            "protect",
                                                            "endprotect",
                                                            "default_decay_time",
                                                            "default_trireg_strength"};
    return lines.contains(word) ? Directive::Line : Directive::None;
}

size_t past_word(std::string_view text, size_t at) {
    while (at < text.size() && is_word(text[at]))
        ++at;
    return at;
}
/// Past the escaped name whose text starts at @p at.
size_t past_escaped(std::string_view text, size_t at) {
    while (at < text.size() && !std::isspace(static_cast<unsigned char>(text[at])))
        ++at;
    return at;
}
size_t past_space(std::string_view text, size_t at) {
    while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at])))
        ++at;
    return at;
}

} // namespace

std::string define_on(std::string_view text, int line) {
    size_t start = 0;
    for (; line > 1; --line) {
        const auto end = text.find('\n', start);
        if (end == std::string_view::npos)
            return {};
        start = end + 1;
    }
    const auto tick = text.find("`define", start);
    if (tick == std::string_view::npos ||
        text.substr(start, tick - start).find('\n') != std::string_view::npos)
        return {};
    std::string found(text.substr(start, past_line(text, tick) - start));
    std::fill_n(found.begin(), tick - start, ' ');
    return found + "\n";
}

std::vector<std::string> macros_called(std::string_view text) {
    std::vector<std::string> found;
    for (size_t at = text.find('`'); at < text.size(); at = text.find('`', at)) {
        if (text.compare(at, 2, "``") == 0) { // in a```B the call is behind it
            at += 2;
            continue;
        }
        const auto end = past_word(text, ++at);
        if (end > at && directive(text.substr(at, end - at)) == Directive::None)
            found.emplace_back(text.substr(at, end - at));
        at = std::max(at, end);
    }
    return found;
}

void may_declare(std::string_view text, const std::function<void(std::string_view)>& f) {
    static const std::unordered_set<std::string_view> opens{
        "module", "macromodule", "interface", "program", "package", "class", "primitive"};
    static const std::unordered_set<std::string_view> between{"automatic", "static", "virtual"};
    bool next = false;     // a name follows
    bool in_type = false;  // in a typedef, up to its `;`
    size_t depth = 0;      // of its braces
    for (size_t at = 0; at < text.size();) {
        if (const auto past = past_quiet(text, at); past != at) {
            at = past;
        } else if (text[at] == '`') {
            const auto end = past_word(text, at + 1);
            if (text.substr(at + 1, end - at - 1) == "include") {
                const auto line = text.substr(end, past_line(text, end) - end);
                if (const auto first = line.find_first_of("\"<"); first != line.npos)
                    if (const auto last = line.find_first_of("\">", first + 1); last != line.npos) {
                        const auto path = line.substr(first + 1, last - first - 1);
                        const auto slash = path.find_last_of("/\\");
                        f(slash == path.npos ? path : path.substr(slash + 1));
                    }
            }
            at = std::max(end, at + 1);
        } else if (is_word(text[at])) {
            const auto start = at;
            at = past_word(text, at);
            const auto word = text.substr(start, at - start);
            if (opens.contains(word)) {
                next = true;
            } else if (word == "typedef") {
                in_type = true;
                depth = 0;
            } else if ((next && !between.contains(word)) || (in_type && depth == 0)) {
                f(word);
                next = false;
            }
        } else {
            if (in_type) {
                depth += text[at] == '{';
                depth -= text[at] == '}' && depth > 0;
                in_type = text[at] != ';' || depth > 0;
            }
            ++at;
        }
    }
}

/// Past the `undef of @p name in @p text from @p at on, or npos.  One in a
/// conditional that starts there does not count: it may not be read.  Nor does one
/// behind the branch that @p at is in: without that branch nothing is defined.
static size_t past_undef(std::string_view text, size_t at, std::string_view name) {
    int depth = 0;
    while (at < text.size()) {
        if (const auto past = past_quiet(text, at); past != at) {
            at = past;
            continue;
        }
        if (text[at] != '`') {
            ++at;
            continue;
        }
        const auto end = past_word(text, at + 1);
        const auto word = text.substr(at + 1, end - at - 1);
        const auto kind = directive(word);
        if (depth == 0 && (kind == Directive::Else || kind == Directive::End))
            return std::string_view::npos;
        depth += kind == Directive::If;
        depth -= kind == Directive::End;
        at = std::max(end, at + 1);
        if (word == "undef" && depth == 0) {
            const auto start = past_space(text, end);
            if (at = past_word(text, start); text.substr(start, at - start) == name)
                return at;
        }
    }
    return std::string_view::npos;
}

/// Past the blanks, comments and ends of continued lines at @p at.
static size_t past_gap(std::string_view text, size_t at) {
    while (at < text.size()) {
        auto past = past_space(text, at);
        if (past < text.size() && text[past] == '/')
            past = past_quiet(text, past);
        else if (text.compare(past, 2, "\\\n") == 0 || text.compare(past, 3, "\\\r\n") == 0)
            ++past;
        if (past == at)
            break;
        at = past;
    }
    return at;
}

/// Past the parenthesis that ends the one at @p at, or the end of @p text.  Calls
/// @p between at each comma of its own, and at that end.
static size_t past_parentheses(std::string_view text, size_t at,
                               const std::function<void(size_t)>& between = {}) {
    int depth = 0;
    while (at < text.size()) {
        if (const auto past = past_quiet(text, at); past != at) {
            at = past;
            continue;
        }
        const char c = text[at];
        depth += c == '(' || c == '[' || c == '{';
        depth -= c == ')' || c == ']' || c == '}';
        if (between && (depth == 0 || (depth == 1 && c == ',')))
            between(at);
        ++at;
        if (depth == 0)
            return at;
    }
    return at;
}

/// Past what the directive that ends at @p at asks for: a name, or `(A && B)`.
static size_t past_condition(std::string_view text, size_t at) {
    at = past_gap(text, at);
    return text.compare(at, 1, "(") == 0 ? past_parentheses(text, at) : past_word(text, at);
}

struct Params {
    std::vector<std::string_view> params, defaults; ///< as in DefineText
    size_t end{0};
};
/// Of the `define in @p line whose parenthesis is at @p at.
static Params params_at(std::string_view line, size_t at) {
    Params found;
    auto from = at + 1;
    found.end = past_parentheses(line, at, [&](size_t to) {
        const auto name = past_gap(line, from);
        const auto name_end = std::min(past_word(line, name), to);
        if (name < name_end) {
            found.params.push_back(line.substr(name, name_end - name));
            found.defaults.push_back(line.substr(name_end, to - name_end));
        }
        from = to + 1;
    });
    return found;
}

void each_define(std::string_view text, const std::function<void(const DefineText&)>& f) {
    constexpr std::string_view kDefine = "`define";
    for (auto at = text.find(kDefine); at != text.npos; at = text.find(kDefine, at)) {
        const auto end = past_line(text, at);
        const auto line = text.substr(at, end - at);
        at = end;
        const auto start = past_space(line, kDefine.size());
        auto past = past_word(line, start);
        if (past == start)
            continue;
        DefineText found{line.substr(start, past - start), {}, {}, {}};
        if (line.compare(past, 1, "(") == 0) {
            auto params = params_at(line, past);
            found.params = std::move(params.params);
            found.defaults = std::move(params.defaults);
            past = params.end;
        }
        found.body = line.substr(past);
        f(found);
    }
}

/// Whether the call whose name ends at @p at gives its first, second ... argument: an
/// empty one is left out, and the default stands there.
static std::vector<bool> given_at(std::string_view text, size_t at) {
    std::vector<bool> given;
    const auto open = past_gap(text, at);
    if (text.compare(open, 1, "(") == 0) {
        auto from = open + 1;
        past_parentheses(text, open, [&](size_t to) {
            given.push_back(past_gap(text, from) < to);
            from = to + 1;
        });
    }
    return given;
}

/// What stands before @p at in @p text, of a macro, a default or an argument.
static Before before_in(std::string_view text, size_t at) {
    while (at > 0 && (std::isspace(static_cast<unsigned char>(text[at - 1])) || text[at - 1] == '\\'))
        --at;
    if (at == 0)
        return Before::Nothing;
    if (text[at - 1] == '.' || (at > 1 && text.substr(at - 2, 2) == "::"))
        return Before::Dot;
    // Behind the call of a macro, which can end with a dot.
    if (text[at - 1] == ')') {
        for (size_t depth = 0; at > 0;) {
            --at;
            depth += text[at] == ')';
            if (text[at] == '(' && --depth == 0)
                break;
        }
        while (at > 0 && std::isspace(static_cast<unsigned char>(text[at - 1])))
            --at;
    }
    const auto end = at;
    while (at > 0 && is_word(text[at - 1]))
        --at;
    return at < end && at > 0 && text[at - 1] == '`' ? Before::Dot : Before::Other;
}

WrittenBy written_by(const DefineText& define) {
    WrittenBy found;
    found.params.resize(define.params.size());
    // In these the names of elsewhere stand without a dot.
    bool elsewhere = false;
    each_word(define.body, [&](std::string_view word) {
        elsewhere |= word == "bind" || word == "class" || word == "with";
    });
    const auto read = [&](std::string_view text, int param) {
        struct Open {
            std::string_view macro;
            Before before;
            size_t depth, start, argument{0};
        };
        std::vector<Open> calls;
        size_t depth = 0;
        bool in_string = false; // between `" and `"
        const auto stands = [&](size_t at) -> Stands {
            if (elsewhere)
                return {Before::Dot};
            if (calls.empty())
                return {before_in(text, at)};
            const auto& in = calls.back();
            const auto before = before_in(text.substr(in.start), at - in.start);
            if (before != Before::Nothing)
                return {before};
            return {calls.size() > 1 ? Before::Dot : in.before, std::string(in.macro), in.argument};
        };
        for (size_t at = 0; at < text.size();) {
            if (text.compare(at, 4, "`\\`\"") == 0) {
                at += 4;
                continue;
            }
            if (text.compare(at, 2, "`\"") == 0) {
                in_string = !in_string;
                at += 2;
                continue;
            }
            if (const auto past = in_string ? at : past_quiet(text, at); past != at) {
                at = past;
                continue;
            }
            const char c = text[at];
            const bool escaped = c == '\\' && !in_string;
            if (!escaped && !is_word(c)) {
                depth += c == '(' || c == '[' || c == '{';
                if (c == ')' || c == ']' || c == '}') {
                    if (!calls.empty() && calls.back().depth == depth)
                        calls.pop_back();
                    depth -= depth > 0;
                } else if (c == ',' && !calls.empty() && calls.back().depth == depth) {
                    ++calls.back().argument;
                    calls.back().start = at + 1;
                }
                ++at;
                continue;
            }
            const auto start = at + escaped;
            at = std::max(at + 1, escaped ? past_escaped(text, start) : past_word(text, start));
            const auto word = text.substr(start, at - start);
            const bool call =
                start > 0 && text[start - 1] == '`' && (start < 2 || text[start - 2] != '`');
            if (word.empty() || std::isdigit(static_cast<unsigned char>(word[0])) ||
                (in_string && !call))
                continue;
            auto place = stands(start - (call || escaped));
            if (const auto next = past_gap(text, at);
                !call && place.macro.empty() && place.before != Before::Dot &&
                text.compare(next, 1, ":") == 0 && text.compare(next, 2, "::") != 0)
                place.before = Before::Key;
            if (const auto it = std::ranges::find(define.params, word);
                it != define.params.end() && !call) {
                found.params[size_t(it - define.params.begin())].push_back(std::move(place));
                continue;
            }
            found.words.push_back({std::string(word), call, std::move(place), param,
                                   call ? given_at(text, at) : std::vector<bool>{}});
            if (const auto open = past_gap(text, at); call && text.compare(open, 1, "(") == 0) {
                calls.push_back({word, before_in(text, start - 1), ++depth, open + 1});
                at = open + 1;
            }
        }
    };
    read(define.body, -1);
    for (size_t i = 0; i < define.defaults.size(); ++i)
        if (const auto equals = define.defaults[i].find('='); equals != std::string_view::npos)
            read(define.defaults[i].substr(equals + 1), int(i));
    return found;
}

std::string without_comments(std::string_view text) {
    std::string result(text);
    for (size_t at = 0; at < text.size();) {
        const auto past = past_quiet(text, at);
        if (past == at) {
            ++at;
            continue;
        }
        if (text[at] == '/')
            for (auto i = at; i < past; ++i) {
                // The `\` at the end of a line carries a `define on.
                const auto next = text.substr(i + 1, 2);
                const bool goes_on =
                    text[i] == '\\' && (next.starts_with('\n') || next == "\r\n");
                if (text[i] != '\n' && text[i] != '\r' && !goes_on)
                    result[i] = ' ';
            }
        at = past;
    }
    return result;
}

std::vector<std::string> macro_words(std::string_view text) {
    constexpr std::string_view kDefine = "`define";
    std::vector<std::string_view> words;
    for (auto at = text.find(kDefine); at != text.npos; at = text.find(kDefine, at)) {
        const auto end = past_line(text, at);
        const auto line = text.substr(0, end);
        for (at += kDefine.size(); at < end;) {
            // A comment only: a macro in a string is called when it is of a `" `".
            if (line[at] == '/') {
                at = std::max(past_quiet(line, at), at + 1);
                continue;
            }
            if (line[at] == '\\' && past_escaped(line, at + 1) > at + 1)
                words.push_back(line.substr(at + 1, past_escaped(line, at + 1) - at - 1));
            const auto past = past_word(line, at);
            if (past > at && !std::isdigit(static_cast<unsigned char>(line[at])))
                words.push_back(line.substr(at, past - at));
            at = std::max(past, at + 1);
        }
    }
    std::ranges::sort(words);
    words.erase(std::ranges::unique(words).begin(), words.end());
    return {words.begin(), words.end()};
}

void each_include(std::string_view text,
                  const std::function<void(size_t, std::string_view)>& f) {
    constexpr std::string_view kInclude = "`include", kDefine = "`define";
    size_t at = 0;
    for (auto next = text.find(kInclude); next != text.npos; next = text.find(kInclude, at)) {
        while (at < next) {
            if (const auto past = past_quiet(text, at); past != at)
                at = past;
            else if (text.compare(at, kDefine.size(), kDefine) == 0)
                at = past_line(text, at);
            else
                ++at;
        }
        if (at != next) // in a comment, or in the text of a macro
            continue;
        const auto first = past_space(text, at += kInclude.size());
        if (first < text.size() && text[first] == '`')
            f(next, text.substr(first, past_word(text, first + 1) - first));
        if (first >= text.size() || (text[first] != '"' && text[first] != '<'))
            continue;
        const auto last = text.find_first_of("\">\n", first + 1);
        if (last == text.npos || text[last] == '\n')
            continue;
        f(next, text.substr(first, last - first));
        at = last + 1;
    }
}

std::vector<std::string> includes_in(std::string_view text) {
    std::vector<std::string> found;
    each_include(text, [&](size_t, std::string_view path) { found.emplace_back(path); });
    std::ranges::sort(found);
    return found;
}

std::string included_path(std::string_view spelling) {
    std::string path(spelling.substr(1));
    std::ranges::replace(path, '\\', '/');
    for (const std::string_view up : {"/../", "/./"})
        if (const auto after = path.rfind(up); after != path.npos)
            path.erase(0, after + up.size());
    while (path.starts_with("../") || path.starts_with("./"))
        path.erase(0, path.find('/') + 1);
    return path;
}

bool is_included_as(std::string_view uri, std::string_view path) {
    return uri.size() > path.size() && uri.ends_with(path) &&
           uri[uri.size() - path.size() - 1] == '/';
}

void each_call_text(std::string_view text, const std::function<void(std::string_view)>& f) {
    for (auto at = text.find('`'); at < text.size(); at = text.find('`', at)) {
        const auto end = past_word(text, at + 1);
        if (end == at + 1) {
            ++at;
            continue;
        }
        // A `define takes no blank before it, a call does.
        auto open = past_word(text, past_space(text, end));
        if (text.substr(at, end - at) != "`define")
            open = past_gap(text, end);
        at = end;
        if (text.compare(open, 1, "(") != 0)
            continue;
        at = past_parentheses(text, open); // with the calls in it
        f(text.substr(open, at - open));
    }
}

bool joins_words(std::string_view body) {
    if (body.find('`') == body.npos)
        return false;
    if (body.find("``") != body.npos)
        return true;
    for (size_t at = 1; at < body.size(); ++at) {
        const bool behind = is_word(body[at - 1]) || body[at - 1] == ')';
        if ((behind && body[at] == '`') || (body[at - 1] == ')' && is_word(body[at])))
            return true;
    }
    return false;
}

bool joins_a_call(std::string_view body) {
    for (auto at = body.find('`'); at < body.size(); at = body.find('`', at)) {
        const auto end = past_word(body, at + 1);
        if (end > at + 1 && body.compare(end, 1, "`") == 0)
            return true;
        at = std::max(end, at + 1);
    }
    return false;
}

bool made_of(std::string_view name, const std::function<bool(std::string_view)>& has) {
    std::vector<bool> reached(name.size() + 1);
    reached[0] = true;
    for (size_t at = 0; at < name.size(); ++at)
        for (size_t end = at + 1; reached[at] && end <= name.size(); ++end)
            // A number is no word, see each_word().
            if (!reached[end] && ((name[at] >= '0' && name[at] <= '9') ||
                                  has(name.substr(at, end - at))))
                reached[end] = true;
    return reached[name.size()];
}

void each_macro(std::string_view text, const std::function<size_t(const MacroPlace&)>& f) {
    std::vector<std::string_view> params; // of the `define that ends at `body_end`
    size_t body_end = 0;
    bool in_string = false; // between `" and `"
    const auto is_param = [&](std::string_view word, size_t at) {
        return at < body_end && std::ranges::find(params, word) != params.end();
    };
    // Every file is read so when it is indexed: only these characters matter.
    static constexpr auto kStops = [] {
        std::array<bool, 256> stops{};
        stops['`'] = stops['"'] = stops['/'] = stops['\\'] = true;
        return stops;
    }();
    const auto next_stop = [&](size_t at) {
        while (at < text.size() && !kStops[static_cast<unsigned char>(text[at])])
            ++at;
        return at;
    };
    if (text.find('`') == text.npos)
        return;
    for (size_t at = next_stop(0); at < text.size(); at = next_stop(at)) {
        if (at >= body_end)
            in_string = false;
        if (text[at] == '\\') { // `\a//b ` is a name, not so the `\n` of a string
            at = in_string ? at + 1 : past_escaped(text, at + 1);
            continue;
        }
        if (text[at] != '`') {
            at = std::max(past_quiet(text, at), at + 1);
            continue;
        }
        if (text.compare(at, 4, "`\\`\"") == 0) {
            at += 4;
            continue;
        }
        if (text.compare(at, 2, "``") == 0 || text.compare(at, 2, "`\"") == 0) {
            in_string ^= text[at + 1] == '"';
            at += 2;
            continue;
        }
        auto start = at + 1;
        at = past_word(text, start);
        const auto kind = directive(text.substr(start, at - start));
        const bool asks = kind == Directive::If || text.substr(start, at - start) == "elsif";
        const bool calls = kind == Directive::None;
        if (!calls && !asks && kind != Directive::Define && kind != Directive::Name)
            continue;
        if (!calls) {
            start = past_gap(text, at);
            if (asks && text.compare(start, 1, "(") == 0) { // `ifdef (A && B)
                at = past_parentheses(text, start);
                each_word(text.substr(start, at - start), [&](std::string_view word) {
                    f({word, size_t(word.data() - text.data()), false, false});
                });
                continue;
            }
            at = past_word(text, start); // the text of a `define is looked at as well
        }
        if (at == start && text.compare(start, 1, "\\") == 0)
            at = past_escaped(text, ++start);
        const auto word = text.substr(start, at - start);
        if (word.empty()) {
            at = std::max(at, start);
            continue;
        }
        // `get_``k and `a```B name what the words make together.
        std::string made(is_param(word, start) ? "*" : word);
        size_t parts = 1;
        while (text.compare(at, 2, "``") == 0) {
            const bool a_call = text.compare(at + 2, 1, "`") == 0;
            const auto from = at + 2 + a_call;
            const auto end = past_word(text, from);
            if (end == from)
                break;
            const auto part = text.substr(from, end - from);
            made += "``";
            made += a_call || is_param(part, from) ? "*" : part;
            ++parts;
            at = end;
        }
        if (kind == Directive::Define) {
            if (start >= body_end) // not in the text of another
                params.clear();
            body_end = std::max(body_end, past_line(text, start));
            if (text.compare(at, 1, "(") == 0)
                std::ranges::move(params_at(text.substr(0, body_end), at).params,
                                  std::back_inserter(params));
        }
        const bool is_made = parts > 1 || made == "*";
        const auto next = f({is_made ? std::string_view(made) : word, start,
                             kind == Directive::Define && !is_made, is_made});
        at = next ? next : at;
    }
}

bool makes_macro(std::string_view made, std::string_view name,
                 const std::function<bool(std::string_view)>& can_be) {
    std::vector<bool> reached(name.size() + 1); // how much of the name the parts so far can be
    reached[0] = true;
    bool any = false; // the part before is a `*`, and what is made of two can be of one
    for (size_t at = 0; at <= made.size();) {
        const auto end = std::min(made.find("``", at), made.size());
        const auto part = made.substr(at, end - at);
        at = end + 2;
        if (part == "*" && any)
            continue;
        any = part == "*";
        std::vector<bool> next(reached.size());
        for (size_t from = 0; from < reached.size(); ++from) {
            if (!reached[from])
                continue;
            if (!any) {
                if (name.substr(from).starts_with(part))
                    next[from + part.size()] = true;
                continue;
            }
            for (size_t to = from; to < next.size(); ++to)
                if (!next[to] && (to == from || can_be(name.substr(from, to - from))))
                    next[to] = true;
        }
        reached = std::move(next);
    }
    return reached[name.size()];
}

bool is_directive(std::string_view word) { return directive(word) != Directive::None; }

int macro_written_on(std::string_view text, std::string_view name) {
    size_t found = std::string_view::npos;
    each_macro(text, [&](const MacroPlace& at) -> size_t {
        if (at.made || at.name != name)
            return 0;
        if (at.defines)
            if (const auto past = past_undef(text, at.offset + name.size(), name);
                past != std::string_view::npos)
                return past;
        found = at.offset;
        return text.size();
    });
    return found == std::string_view::npos
               ? 0
               : 1 + int(std::ranges::count(text.substr(0, found), '\n'));
}

/// UnreadName::binds and inherits, of a file.
static std::pair<bool, bool> without_a_dot(std::string_view text) {
    bool binds = false, inherits = false, whole = false;
    const auto code = only_code(text);
    text = code;
    each_word(text, [&](std::string_view word) {
        whole |= word == "module" || word == "interface" || word == "package" || word == "program";
        binds |= word == "bind";
        inherits |= word == "class" || word == "with";
        if (word != "function" && word != "task" && word != "constraint")
            return;
        const auto at = size_t(word.data() - text.data()) + word.size();
        auto head = text.substr(at, std::min(text.find_first_of("(;{", at), text.size()) - at);
        while (!head.empty() && std::isspace(static_cast<unsigned char>(head.back())))
            head.remove_suffix(1);
        while (!head.empty() && is_word(head.back()))
            head.remove_suffix(1);
        inherits |= head.ends_with("::");
        binds |= head.ends_with(".");
    });
    // A file that is `include`d somewhere, which can be in a class.
    inherits |= !whole;
    return {binds, inherits};
}

std::vector<UnreadName> unread_names(std::string_view text, const Graph& graph,
                                     std::string_view only, const Writers& writers) {
    std::unordered_set<uint64_t> read;
    const auto key = [](int line, int col) {
        return (uint64_t(uint32_t(line)) << 32) | uint32_t(col);
    };
    const auto wanted = only.empty() ? kNone : graph.find(only);
    if (only.empty())
        read.reserve(graph.uses.size() + graph.decls.size());
    for (const auto& use : graph.uses)
        if (use.macro == kNone && (only.empty() || use.name == wanted))
            read.insert(key(use.line, use.col));
    for (const auto& decl : graph.decls)
        if (decl.macro == kNone && (only.empty() || decl.name == wanted))
            read.insert(key(decl.line, decl.col));

    for (const auto& at : graph.pasted)
        read.insert(key(at.line, at.col));
    std::unordered_set<uint64_t> written; // by a macro that is called there
    if (!writers.empty()) {
        for (const auto& use : graph.uses)
            if (use.macro != kNone && use.name == wanted)
                written.insert(key(use.line, use.col));
        for (const auto& decl : graph.decls)
            if (decl.macro != kNone && decl.name == wanted)
                written.insert(key(decl.call_line, decl.call_col));
    }

    const auto* keywords = slang::parsing::LexerFacts::getKeywordTable(
        slang::parsing::LexerFacts::getDefaultKeywordVersion(slang::LanguageVersion::Default));
    size_t depth = 0;
    std::vector<UnreadName> found;
    int line = 1;
    size_t line_start = 0, counted = 0;
    const auto place_of = [&](size_t start) {
        for (; counted < start; ++counted)
            if (text[counted] == '\n') {
                ++line;
                line_start = counted + 1;
            }
        return lsp_column_width(text.substr(line_start, start - line_start));
    };
    struct Open {
        std::string_view macro;
        size_t tick, depth, argument{0};
        bool written{false}; ///< the name, by it or by what it is given
    };
    std::vector<Open> calls;
    std::optional<std::pair<bool, bool>> context;
    /// The call at @p tick of the macro whose name ends at @p end.
    const auto called = [&](std::string_view macro, size_t tick, size_t end) {
        const auto col = place_of(tick);
        // What a call in the arguments of another writes has the place of that,
        // or its own when that is read as a system task.
        const bool written_here = written.contains(key(line, col)) ||
                                  std::ranges::any_of(calls, &Open::written);
        const auto it = writers.find(std::string(macro));
        if (it == writers.end() || written_here)
            return written_here;
        const auto given = given_at(text, end);
        if (!context)
            context = without_a_dot(text);
        const auto site = calls.empty() ? before_in(text, tick) : Before::Dot;
        UnreadName each{only, tick, line, col, {}};
        for (const auto& how : it->second) {
            if (how.param >= 0 && size_t(how.param) < given.size() && given[size_t(how.param)])
                continue;
            each.writer = it->first;
            each.key |= how.before == Before::Key;
            each.dotted |= how.before == Before::Dot ||
                           (how.before == Before::Nothing && site == Before::Dot);
        }
        each.call = calls.empty() ? std::string_view::npos : calls.front().tick;
        std::tie(each.binds, each.inherits) = *context;
        if (!each.writer.empty())
            found.push_back(std::move(each));
        return false;
    };
    const auto add = [&](std::string_view name, size_t start) {
        if (!only.empty() && name != only)
            return;
        const auto col = place_of(start);
        if (read.contains(key(line, col)))
            return;
        UnreadName each{name, start, line, col, {}};
        if (!calls.empty()) {
            each.macro = calls.back().macro;
            each.argument = calls.back().argument;
            each.call = calls.front().tick;
        }
        auto before = start;
        while (before > 0 && std::isspace(static_cast<unsigned char>(text[before - 1])))
            --before;
        each.dotted = before > 0 && (text[before - 1] == '.' ||
                                     (before > 1 && text.substr(before - 2, 2) == "::"));
        found.push_back(each);
    };
    for (size_t at = 0; at < text.size();) {
        const char c = text[at];
        if (const auto past = past_quiet(text, at); past != at) {
            at = past;
        } else if (c == '`') {
            const auto end = past_word(text, at + 1);
            const auto name = text.substr(at + 1, end - at - 1);
            if (name.empty()) {
                ++at;
                continue;
            }
            const auto tick = at;
            at = end;
            switch (directive(name)) {
            case Directive::If:
            case Directive::Name:
                at = past_condition(text, at);
                break;
            case Directive::Else:
                if (name == "elsif")
                    at = past_condition(text, at);
                break;
            case Directive::End:
                break;
            case Directive::Line:
            case Directive::Define:
                at = past_line(text, at);
                break;
            case Directive::None: {
                const bool wrote = !writers.empty() && called(name, tick, end);
                if (const auto open = past_gap(text, at); text.compare(open, 1, "(") == 0) {
                    calls.push_back({name, tick, ++depth, 0, wrote});
                    at = open + 1;
                }
                break;
            }
            }
        } else if (c == '\\') {
            const auto start = at;
            while (at < text.size() && !std::isspace(static_cast<unsigned char>(text[at])))
                ++at;
            add(text.substr(start + 1, at - start - 1), start);
        } else if (is_word(c)) {
            const auto start = at;
            at = past_word(text, at);
            const auto name = text.substr(start, at - start);
            if (!std::isdigit(static_cast<unsigned char>(c)) && c != '$' &&
                (start == 0 || text[start - 1] != '\'') && (!keywords || !keywords->contains(name)))
                add(name, start);
        } else {
            if (c == '(' || c == '[' || c == '{') {
                ++depth;
            } else if (c == ')' || c == ']' || c == '}') {
                if (!calls.empty() && calls.back().depth == depth)
                    calls.pop_back();
                depth -= depth > 0;
            } else if (c == ',' && !calls.empty() && calls.back().depth == depth) {
                ++calls.back().argument;
            }
            ++at;
        }
    }
    return found;
}

std::vector<UnreadName> unread_includes(std::string_view text, const Includes& wanted) {
    std::vector<UnreadName> found;
    if (wanted.empty())
        return found;
    const auto [binds, inherits] = without_a_dot(text);
    each_include(text, [&](size_t at, std::string_view spelling) {
        const auto it = wanted.find(std::string(spelling));
        if (it == wanted.end())
            return;
        UnreadName each;
        each.offset = at;
        each.line = 1 + int(std::ranges::count(text.substr(0, at), '\n'));
        each.dotted = it->second.dotted;
        each.binds = binds;
        each.inherits = inherits;
        each.includes = true;
        each.file = it->second.file;
        found.push_back(std::move(each));
    });
    return found;
}

namespace {

void blank(std::string& in, size_t start, size_t end) {
    for (auto i = start; i < end; ++i)
        if (in[i] != '\n' && in[i] != '\r')
            in[i] = ' ';
}

struct Chain {
    std::vector<std::pair<size_t, size_t>> branches;
    std::vector<std::string_view> conditions; ///< of each; empty for an `else
    bool inverted{false};                     ///< the first is an `ifndef
    size_t start{0}, end{0};                  ///< with its directives
};
/// Where each branch of each conditional in @p text is, and where the directives are.
std::pair<std::vector<Chain>, std::vector<std::pair<size_t, size_t>>>
conditionals(std::string_view text) {
    std::vector<Chain> chains;
    std::vector<size_t> open;
    std::vector<std::pair<size_t, size_t>> directives;
    /// What the directive from @p tick to @p end asks for.
    const auto condition = [&](size_t tick, size_t end) {
        const auto start = std::min(past_gap(text, past_word(text, tick + 1)), end);
        return text.substr(start, end - start);
    };
    for (size_t at = 0; at < text.size();) {
        if (const auto past = past_quiet(text, at); past != at) {
            at = past;
            continue;
        }
        if (text[at] != '`') {
            ++at;
            continue;
        }
        const auto tick = at;
        at = past_word(text, at + 1);
        const auto name = text.substr(tick + 1, at - tick - 1);
        switch (directive(name)) {
        case Directive::If:
            at = past_condition(text, at);
            open.push_back(chains.size());
            chains.push_back({.branches = {{at, text.size()}},
                              .conditions = {condition(tick, at)},
                              .inverted = name == "ifndef",
                              .start = tick,
                              .end = text.size()});
            directives.emplace_back(tick, at);
            break;
        case Directive::Else:
            if (name == "elsif")
                at = past_condition(text, at);
            if (!open.empty()) {
                auto& branches = chains[open.back()].branches;
                branches.back().second = tick;
                branches.emplace_back(at, text.size());
                chains[open.back()].conditions.push_back(
                    name == "elsif" ? condition(tick, at) : std::string_view{});
                directives.emplace_back(tick, at);
            }
            break;
        case Directive::End:
            if (!open.empty()) {
                chains[open.back()].branches.back().second = tick;
                chains[open.back()].end = at;
                open.pop_back();
                directives.emplace_back(tick, at);
            }
            break;
        case Directive::Define:
            at = past_line(text, at);
            break;
        default:
            at = std::max(at, tick + 1);
            break;
        }
    }
    return {std::move(chains), std::move(directives)};
}

/// Whether @p each is in a branch with none of the lines @p read: it was not taken.
bool not_taken(std::string_view text, const std::vector<Chain>& chains, const UnreadName& each,
               const std::set<int>& read) {
    std::optional<std::pair<size_t, size_t>> in;
    for (const auto& chain : chains)
        for (const auto& [start, end] : chain.branches)
            if (start <= each.offset && each.offset < end &&
                (!in || end - start < in->second - in->first))
                in = {start, end};
    if (!in)
        return false;
    const auto lines = [&](size_t from, size_t to) {
        return int(std::ranges::count(text.substr(from, to - from), '\n'));
    };
    // Its first and last line can have text of another.
    const auto inside = read.upper_bound(each.line - lines(in->first, each.offset));
    return inside == read.end() || *inside >= each.line + lines(each.offset, in->second);
}

/// The lines that @p graph has something of.
std::set<int> lines_read(const Graph& graph) {
    std::set<int> read;
    for (const auto& use : graph.uses)
        read.insert(use.line);
    for (const auto& decl : graph.decls)
        if (decl.macro == kNone) // else it is a line of the file that defines that
            read.insert(decl.line);
    return read;
}

/// readings() with the macro calls at @p calls written as those of a system task;
/// without any, only if one of @p unread is in a branch with none of the lines
/// @p read: it was not taken.
std::vector<Rewritten> readings_with(std::string_view text, const std::set<size_t>& calls,
                                     const std::vector<UnreadName>& unread,
                                     const std::set<int>& read) {
    std::string base(text);
    for (const auto tick : calls)
        base[tick] = '$';
    const auto end_of_call = [&](std::string_view in, size_t tick) {
        const auto end = past_word(in, tick);
        const auto open = past_gap(in, end);
        return in.compare(open, 1, "(") == 0 ? past_parentheses(in, open) : end;
    };
    const auto calls_of = [&](std::string_view in) {
        std::vector<CallText> found;
        for (const auto tick : calls)
            if (in[tick] == '$' && (found.empty() || found.back().end <= tick))
                found.push_back({tick, end_of_call(in, tick)});
        return found;
    };

    const auto [chains, directives] = conditionals(text);

    if (calls.empty() && std::ranges::none_of(unread, [&](const auto& each) {
            return not_taken(text, chains, each, read);
        }))
        return {};
    std::vector<Rewritten> result;
    if (!calls.empty())
        result.push_back({base, {}, calls_of(base)});
    size_t most = 0;
    for (const auto& chain : chains)
        most = std::max(most, chain.branches.size());
    auto all = base;
    for (const auto& [start, end] : directives)
        blank(all, start, end);
    for (size_t pick = 0; pick < most && most > 1; ++pick) {
        auto one = all;
        for (const auto& chain : chains)
            for (size_t i = 0; i < chain.branches.size(); ++i)
                if (i != std::min(pick, chain.branches.size() - 1))
                    blank(one, chain.branches[i].first, chain.branches[i].second);
        auto found = calls_of(one);
        result.push_back({std::move(one), {}, std::move(found)});
    }
    if (!chains.empty())
        result.push_back({all, {}, calls_of(all)});
    // `$m(a)` is no member of a class, nor of a covergroup.
    struct Around {
        std::string_view before, after;
    };
    for (const auto& around : {Around{"function void unread_names__; ", "; endfunction "},
                               Around{"coverpoint ", "; "}}) {
        if (calls.empty())
            break;
        Rewritten wrapped;
        size_t from = 0, counted = 0;
        int line = 1;
        for (const auto tick : calls) {
            if (tick < from)
                continue;
            const auto end = end_of_call(all, tick);
            const auto insert = [&](size_t at, std::string_view what) {
                wrapped.text.append(all, from, at - from);
                const auto line_start = wrapped.text.rfind('\n') + 1;
                line += int(
                    std::ranges::count(std::string_view(all).substr(counted, at - counted), '\n'));
                counted = at;
                wrapped.inserted.push_back(
                    {line, lsp_column_width(std::string_view(wrapped.text).substr(line_start)),
                     int(what.size())});
                wrapped.text += what;
                from = at;
            };
            insert(tick, around.before);
            const auto start = wrapped.text.size();
            wrapped.text.append(all, from, end - from);
            from = end;
            wrapped.calls.push_back({start, wrapped.text.size()});
            insert(end, around.after);
        }
        wrapped.text.append(all, from);
        result.push_back(std::move(wrapped));
    }
    return result;
}

} // namespace

void only_not_taken(std::string_view text, const Graph& graph, std::vector<UnreadName>& places) {
    if (places.empty())
        return;
    const auto chains = conditionals(text).first;
    const auto read = lines_read(graph);
    std::erase_if(places,
                  [&](const auto& each) { return !not_taken(text, chains, each, read); });
}

bool taken_with(std::string_view text, size_t a, size_t b) {
    for (const auto& chain : conditionals(text).first)
        for (const auto& [start, end] : chain.branches)
            if (start <= a && a < end && !(start <= b && b < end))
                return false;
    return true;
}

std::string reading_around(std::string_view text, size_t at, const std::vector<size_t>& without) {
    std::string result(text);
    const auto [chains, directives] = conditionals(text);
    for (const auto& [start, end] : directives)
        blank(result, start, end);
    for (const auto& chain : chains) {
        const auto has = [](const auto& branch, size_t offset) {
            return branch.first <= offset && offset < branch.second;
        };
        auto taken = std::ranges::find_if(
            chain.branches, [&](const auto& branch) { return has(branch, at); });
        if (taken == chain.branches.end())
            taken = std::ranges::find_if(chain.branches, [&](const auto& branch) {
                return std::ranges::none_of(without, [&](size_t each) { return has(branch, each); });
            });
        for (auto it = chain.branches.begin(); it != chain.branches.end(); ++it)
            if (it != taken)
                blank(result, it->first, it->second);
    }
    return result;
}

/// The backticks of the macro calls in @p text that have @p at between their parentheses.
static std::vector<size_t> calls_around(std::string_view text, size_t at) {
    std::vector<size_t> found;
    each_macro(text, [&](const MacroPlace& place) -> size_t {
        if (place.offset >= at)
            return text.size();
        const auto open = past_gap(text, past_word(text, place.offset));
        if (place.defines || place.made || text[place.offset - 1] != '`' || open >= at ||
            text[open] != '(')
            return 0;
        const auto end = past_parentheses(text, open);
        if (at < end || end == text.size())
            found.push_back(place.offset - 1);
        return 0;
    });
    return found;
}

/// Writes into @p result what a `define has at [@p start, @p end) of @p code, as it is
/// written anywhere else: without what only a `define has, each as wide as it was.
static void code_of_define(std::string_view code, size_t start, size_t end, std::string& result) {
    const auto put = [&](size_t at, std::string_view what) {
        result.replace(at, what.size(), what);
    };
    for (auto i = start; i < end; ++i) {
        const auto rest = code.substr(i, end - i);
        if (code[i] == '\\' && (code[i + 1] == '\n' || code[i + 1] == '\r')) {
            put(i, " ");
        } else if (rest.starts_with("``")) { // `a``_b` is one word
            const bool joins = i > start && is_word(code[i - 1]) && i + 2 < end &&
                               is_word(code[i + 2]);
            put(i++, joins ? "__" : "  ");
        } else if (rest.starts_with("`\"")) {
            put(i++, " \"");
        } else if (rest.starts_with("`\\`\"")) {
            put(i, "  \\\"");
            i += 3;
        }
    }
}

std::optional<std::string> reading_at(std::string_view text, const Graph& graph, int line, int col,
                                      size_t at) {
    std::optional<std::string> result;
    std::vector<UnreadName> here(1);
    here.front().offset = at;
    here.front().line = line;
    only_not_taken(text, graph, here);
    if (!here.empty()) {
        result.emplace(text);
        const auto chains = conditionals(text).first;
        const auto holds = [&](const auto& branch) {
            return branch.first <= at && at < branch.second;
        };
        // What the branches around the place say of the macros they ask for.
        std::map<std::string_view, bool> defined;
        for (const auto& chain : chains)
            if (std::ranges::any_of(chain.branches, holds))
                for (size_t i = 0; i < chain.branches.size(); ++i) {
                    const bool taken = holds(chain.branches[i]);
                    if (!chain.conditions[i].empty())
                        defined.emplace(chain.conditions[i], taken != (i == 0 && chain.inverted));
                    if (taken)
                        break;
                }
        // The same everywhere; of any other macro the parse knows.
        for (const auto& chain : chains) {
            size_t taken = 0;
            bool known = true;
            for (; taken < chain.branches.size(); ++taken) {
                if (holds(chain.branches[taken]) || chain.conditions[taken].empty())
                    break;
                const auto it = defined.find(chain.conditions[taken]);
                known = it != defined.end();
                if (!known || it->second != (taken == 0 && chain.inverted))
                    break;
            }
            if (!known)
                continue;
            const bool any = taken < chain.branches.size();
            blank(*result, chain.start, any ? chain.branches[taken].first : chain.end);
            if (any)
                blank(*result, chain.branches[taken].second, chain.end);
        }
    }
    const auto code = without_comments(result ? std::string_view(*result) : text);
    each_define(code, [&](const DefineText& define) {
        const auto begin_of = [&](std::string_view part) { return size_t(part.data() - code.data()); };
        const auto has = [&](std::string_view part) {
            return begin_of(part) <= at && at <= begin_of(part) + part.size();
        };
        auto here = define.body;
        for (auto given : define.defaults)
            if (const auto equals = given.find('='); equals != given.npos)
                if (given.remove_prefix(equals + 1); has(given))
                    here = given;
        if (!has(here))
            return;
        if (!result)
            result.emplace(text);
        const auto start = begin_of(here), end = start + here.size();
        blank(*result, code.rfind('`', begin_of(define.name)), start);
        blank(*result, end, begin_of(define.body) + define.body.size());
        code_of_define(code, start, end, *result);
    });
    // An argument that the macro does not use, or of one nobody defines.
    const auto is_here = [&](const auto& name) {
        return name.line == line && name.col == col && name.macro == kNone;
    };
    if (const auto calls = calls_around(text, at);
        !calls.empty() && std::ranges::none_of(graph.uses, is_here) &&
                                                  std::ranges::none_of(graph.decls, is_here)) {
        if (!result)
            result.emplace(text);
        for (const auto tick : calls)
            (*result)[tick] = '$';
    }
    return result;
}

bool in_design_unit(std::string_view text, size_t at) {
    static const std::unordered_set<std::string_view> opens{"module", "macromodule", "package",
                                                            "interface", "program"};
    static const std::unordered_set<std::string_view> closes{"endmodule", "endpackage",
                                                             "endinterface", "endprogram"};
    auto code = only_code(text);
    each_define(text, [&](const DefineText& define) {
        blank(code, size_t(define.name.data() - text.data()),
              size_t(define.body.data() - text.data()) + define.body.size());
    });
    std::optional<size_t> opened;
    std::string_view before;
    each_word(std::string_view(code).substr(0, at), [&](std::string_view word) {
        if (closes.contains(word) || (word == "class" && before == "interface"))
            opened.reset();
        else if (opens.contains(word) && before != "virtual" && before != "extern")
            opened = size_t(word.data() - code.data());
        before = word;
    });
    return opened && taken_with(text, *opened, at);
}

std::vector<Rewritten> readings(std::string_view text, const Graph& graph,
                                const std::vector<UnreadName>& unread) {
    const auto read = lines_read(graph);
    auto result = readings_with(text, {}, unread, read);
    std::set<size_t> calls;
    for (const auto& each : unread)
        if (each.call != std::string_view::npos)
            calls.insert(each.call);
    if (!calls.empty())
        std::ranges::move(readings_with(text, calls, unread, read), std::back_inserter(result));
    return result;
}

} // namespace names
