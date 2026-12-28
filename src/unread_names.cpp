#include "unread_names.hpp"

#include "string_utils.hpp"

#include <algorithm>
#include <array>
#include <cctype>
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

/// Past the comment or string at @p at, or @p at.
size_t past_quiet(std::string_view text, size_t at) {
    if (text[at] == '"') {
        for (++at; at < text.size() && text[at] != '"' && text[at] != '\n'; ++at)
            at += text[at] == '\\';
        return std::min(at + 1, text.size());
    }
    if (text.compare(at, 2, "//") == 0)
        return std::min(text.find('\n', at), text.size());
    if (text.compare(at, 2, "/*") == 0) {
        const auto end = text.find("*/", at + 2);
        return end == std::string_view::npos ? text.size() : end + 2;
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
    const auto is_param = [&](std::string_view word, size_t at) {
        return at < body_end && std::ranges::find(params, word) != params.end();
    };
    // Every file is read so when it is indexed: only these characters matter.
    static constexpr auto kStops = [] {
        std::array<bool, 256> stops{};
        stops['`'] = stops['"'] = stops['/'] = true;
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
        if (text[at] != '`') {
            at = std::max(past_quiet(text, at), at + 1);
            continue;
        }
        if (text.compare(at, 4, "`\\`\"") == 0) {
            at += 4;
            continue;
        }
        if (text.compare(at, 2, "``") == 0 || text.compare(at, 2, "`\"") == 0) {
            at += 2;
            continue;
        }
        auto start = at + 1;
        at = past_word(text, start);
        auto word = text.substr(start, at - start);
        const auto kind = directive(word);
        if (kind == Directive::Define || kind == Directive::If || kind == Directive::Name ||
            word == "elsif") {
            start = past_gap(text, at);
            at = past_word(text, start); // the text of a `define is looked at as well
            word = text.substr(start, at - start);
            if (kind == Directive::Define) {
                body_end = past_line(text, start);
                params.clear();
                if (text.compare(at, 1, "(") == 0)
                    params = params_at(text.substr(0, body_end), at).params;
            }
        } else if (kind != Directive::None || word.empty()) {
            at = std::max(at, start);
            continue;
        } else {
            // `get_``k and `a```B call what the words make together.
            std::string made(is_param(word, start) ? "*" : word);
            size_t parts = 1;
            while (text.compare(at, 2, "``") == 0) {
                const bool calls = text.compare(at + 2, 1, "`") == 0;
                const auto from = at + 2 + calls;
                const auto end = past_word(text, from);
                if (end == from)
                    break;
                const auto part = text.substr(from, end - from);
                made += "``";
                made += calls || is_param(part, from) ? "*" : part;
                ++parts;
                at = end;
            }
            if (parts > 1 || made == "*") {
                const auto next = f({made, start, false, true});
                at = next ? next : at;
                continue;
            }
        }
        if (!word.empty()) {
            const auto next = f({word, start, kind == Directive::Define, false});
            at = next ? next : at;
        }
    }
}

bool makes_macro(std::string_view made, std::string_view name,
                 const std::function<bool(std::string_view)>& can_be) {
    const auto end = made.find("``");
    const auto part = made.substr(0, end);
    const auto rest = end == made.npos ? std::string_view{} : made.substr(end + 2);
    if (part != "*")
        return name.starts_with(part) &&
               (end == made.npos ? name == part : makes_macro(rest, name.substr(part.size()), can_be));
    for (size_t size = 0; size <= name.size(); ++size)
        if ((end == made.npos ? size == name.size()
                              : makes_macro(rest, name.substr(size), can_be)) &&
            (size == 0 || can_be(name.substr(0, size))))
            return true;
    return false;
}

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

std::vector<UnreadName> unread_names(std::string_view text, const Graph& graph,
                                     std::string_view only) {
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

    const auto* keywords = slang::parsing::LexerFacts::getKeywordTable(
        slang::parsing::LexerFacts::getDefaultKeywordVersion(slang::LanguageVersion::Default));
    struct Call {
        std::string_view macro;
        size_t tick, depth, argument{0};
    };
    std::vector<Call> calls;
    size_t depth = 0;
    std::vector<UnreadName> found;
    int line = 1;
    size_t line_start = 0, counted = 0;
    const auto add = [&](std::string_view name, size_t start) {
        if (!only.empty() && name != only)
            return;
        for (; counted < start; ++counted)
            if (text[counted] == '\n') {
                ++line;
                line_start = counted + 1;
            }
        const auto col = lsp_column_width(text.substr(line_start, start - line_start));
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
                at = past_word(text, past_space(text, at));
                break;
            case Directive::Else:
                if (name == "elsif")
                    at = past_word(text, past_space(text, at));
                break;
            case Directive::End:
                break;
            case Directive::Line:
            case Directive::Define:
                at = past_line(text, at);
                break;
            case Directive::None:
                if (const auto open = past_space(text, at);
                    open < text.size() && text[open] == '(') {
                    calls.push_back({name, tick, ++depth});
                    at = open + 1;
                }
                break;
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

namespace {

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
        auto end = past_space(in, past_word(in, tick));
        for (size_t depth = 0; end < in.size(); ++end) {
            if (const auto past = past_quiet(in, end); past != end) {
                end = past - 1;
                continue;
            }
            depth += in[end] == '(';
            if (in[end] == ')' && --depth == 0)
                return end + 1;
        }
        return end;
    };
    const auto calls_of = [&](std::string_view in) {
        std::vector<CallText> found;
        for (const auto tick : calls)
            if (in[tick] == '$' && (found.empty() || found.back().end <= tick))
                found.push_back({tick, end_of_call(in, tick)});
        return found;
    };

    // Where each branch of each conditional is.
    struct Chain {
        std::vector<std::pair<size_t, size_t>> branches;
    };
    std::vector<Chain> chains;
    std::vector<size_t> open;
    std::vector<std::pair<size_t, size_t>> directives;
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
            at = past_word(text, past_space(text, at));
            open.push_back(chains.size());
            chains.push_back({{{at, text.size()}}});
            directives.emplace_back(tick, at);
            break;
        case Directive::Else:
            if (name == "elsif")
                at = past_word(text, past_space(text, at));
            if (!open.empty()) {
                auto& branches = chains[open.back()].branches;
                branches.back().second = tick;
                branches.emplace_back(at, text.size());
                directives.emplace_back(tick, at);
            }
            break;
        case Directive::End:
            if (!open.empty()) {
                chains[open.back()].branches.back().second = tick;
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
    const auto blank = [](std::string& in, size_t start, size_t end) {
        for (auto i = start; i < end; ++i)
            if (in[i] != '\n' && in[i] != '\r')
                in[i] = ' ';
    };

    const auto not_taken = [&](const UnreadName& each) {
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
    };
    if (calls.empty() && std::ranges::none_of(unread, not_taken))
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

std::vector<Rewritten> readings(std::string_view text, const Graph& graph,
                                const std::vector<UnreadName>& unread) {
    std::set<int> read;
    for (const auto& use : graph.uses)
        read.insert(use.line);
    for (const auto& decl : graph.decls)
        if (decl.macro == kNone) // else it is a line of the file that defines that
            read.insert(decl.line);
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
