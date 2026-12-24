#include "macro_role.hpp"
#include "../project_root.hpp"
#include "../string_utils.hpp"
#include "../syntax_index.hpp"
#include "../syntax_index_shared.hpp"
#include <slang/parsing/LexerFacts.h>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceManager.h>
#include <toml++/toml.hpp>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <set>
#include <vector>

namespace {

bool is_ident_start(char c) { return std::isalpha((unsigned char)c) || c == '_'; }
bool is_ident_char(char c) { return std::isalnum((unsigned char)c) || c == '_' || c == '$'; }

/// @p body without comments and line continuations, trimmed.  A string
/// literal is kept as written.
std::string code_of_body(std::string_view body) {
    std::string out;
    out.reserve(body.size());
    for (size_t i = 0; i < body.size(); ++i) {
        const char c = body[i];
        if (c == '"') {
            const size_t start = i++;
            while (i < body.size() && body[i] != '"') {
                if (body[i] == '\\')
                    ++i;
                ++i;
            }
            out.append(body.substr(start, std::min(i + 1, body.size()) - start));
            continue;
        }
        if (c == '/' && i + 1 < body.size() && body[i + 1] == '/') {
            // To the end of the source line; a continued line goes on after it.
            while (i < body.size() && body[i] != '\n')
                ++i;
            out += ' ';
            continue;
        }
        if (c == '/' && i + 1 < body.size() && body[i + 1] == '*') {
            const size_t end = body.find("*/", i + 2);
            i = end == std::string_view::npos ? body.size() : end + 1;
            out += ' ';
            continue;
        }
        if (c == '\\' && i + 1 < body.size() && (body[i + 1] == '\n' || body[i + 1] == '\r')) {
            out += ' ';
            continue;
        }
        out += c;
    }
    return trim_copy(out);
}

struct Word {
    std::string_view text;
    size_t offset;
    bool keyword;
};

/// The identifiers of @p code that are not part of a number, a system name or
/// a macro usage, in order, and whether the brackets balance.
struct Scan {
    std::vector<Word> words;
    bool balanced{true};
    bool semicolon{false}; // outside a string
};

Scan scan_code(std::string_view code) {
    static const auto* keywords =
        slang::parsing::LexerFacts::getKeywordTable(slang::parsing::KeywordVersion::v1800_2023);
    Scan scan;
    std::vector<char> stack;
    // Open assignment patterns (`'{`): a `default:` inside one is a key, not
    // the statement keyword.
    int patterns = 0;
    std::vector<bool> stack_pattern;
    for (size_t i = 0; i < code.size(); ++i) {
        const char c = code[i];
        if (c == '"') {
            ++i;
            while (i < code.size() && code[i] != '"') {
                if (code[i] == '\\')
                    ++i;
                ++i;
            }
            continue;
        }
        if (c == ';')
            scan.semicolon = true;
        if (c == '(' || c == '[' || c == '{') {
            stack.push_back(c == '(' ? ')' : c == '[' ? ']' : '}');
            const bool pattern = c == '{' && i > 0 && code[i - 1] == '\'';
            stack_pattern.push_back(pattern);
            patterns += pattern;
            continue;
        }
        if (c == ')' || c == ']' || c == '}') {
            if (stack.empty() || stack.back() != c) {
                scan.balanced = false;
            } else {
                stack.pop_back();
                patterns -= stack_pattern.back();
                stack_pattern.pop_back();
            }
            continue;
        }
        if (is_ident_start(c)) {
            const size_t start = i;
            while (i + 1 < code.size() && is_ident_char(code[i + 1]))
                ++i;
            const char before = start > 0 ? code[start - 1] : ' ';
            // `MACRO, $system, 8'hFF, 1ns: not a keyword of this body.
            if (before == '`' || before == '$' || before == '\'' ||
                std::isdigit((unsigned char)before))
                continue;
            const auto word = code.substr(start, i + 1 - start);
            const bool keyword = keywords && keywords->contains(word) &&
                                 !(patterns > 0 && word == "default");
            scan.words.push_back({word, start, keyword});
        }
    }
    if (!stack.empty())
        scan.balanced = false;
    return scan;
}

bool is_one_of(std::string_view word, std::initializer_list<std::string_view> set) {
    return std::find(set.begin(), set.end(), word) != set.end();
}

/// begin/end, case/endcase and fork/join pair up in @p words.
bool blocks_balance(const std::vector<Word>& words) {
    int begin = 0, kase = 0, fork = 0;
    for (const auto& w : words) {
        if (w.text == "begin")
            ++begin;
        else if (w.text == "end")
            --begin;
        else if (is_one_of(w.text, {"case", "casex", "casez", "randcase"}))
            ++kase;
        else if (w.text == "endcase")
            --kase;
        else if (w.text == "fork")
            ++fork;
        else if (is_one_of(w.text, {"join", "join_any", "join_none"}))
            --fork;
        if (begin < 0 || kase < 0 || fork < 0)
            return false;
    }
    return begin == 0 && kase == 0 && fork == 0;
}

std::string_view strip_backtick(std::string_view name) {
    return name.starts_with('`') ? name.substr(1) : name;
}

} // namespace

std::optional<std::string_view> macro_role_for_body(std::string_view body, bool function_like,
                                                    const MacroOptions& macros) {
    const std::string code = code_of_body(body);
    if (code.empty())
        return std::nullopt;

    // A wrapper -- the whole body one usage, `X or `X(...): what it expands
    // to is what the inner macro expands to.  With more code after the usage
    // (`ASSERT_EXPR(x);) the body is classified as any other.
    if (code.front() == '`') {
        size_t end = 1;
        while (end < code.size() && is_ident_char(code[end]))
            ++end;
        const std::string_view inner = std::string_view(code).substr(1, end - 1);
        // Whitespace may sit between the name and its arguments, and
        // code_of_body() already turned comments and line continuations
        // there into spaces.
        size_t past = end;
        while (past < code.size() && std::isspace(static_cast<unsigned char>(code[past])))
            ++past;
        if (past < code.size() && code[past] == '(') {
            int depth = 0;
            for (; past < code.size(); ++past) {
                const char c = code[past];
                if (c == '"') {
                    for (++past; past < code.size() && code[past] != '"'; ++past)
                        if (code[past] == '\\')
                            ++past;
                } else if (c == '(' || c == '[' || c == '{') {
                    ++depth;
                } else if ((c == ')' || c == ']' || c == '}') && --depth == 0) {
                    ++past;
                    break;
                }
            }
            if (depth != 0)
                past = std::string::npos;
        }
        if (past != std::string::npos &&
            std::all_of(code.begin() + static_cast<std::ptrdiff_t>(std::min(past, code.size())),
                        code.end(), [](char c) { return std::isspace(static_cast<unsigned char>(c)); }))
            return macro_configured_role(macros, inner);
    }
    const Scan scan = scan_code(code);
    if (!scan.balanced || !blocks_balance(scan.words))
        return std::nullopt;

    const bool starts_with_word = is_ident_start(code.front());
    const std::string_view first =
        starts_with_word && !scan.words.empty() ? scan.words.front().text : std::string_view{};
    // The last word, or for a block's end label (`end : blk`) the word before
    // the label.
    std::string_view last;
    bool ends_with_word = false;
    if (!scan.words.empty()) {
        const Word& w = scan.words.back();
        ends_with_word = w.offset + w.text.size() == code.size();
        last = w.text;
        if (ends_with_word && scan.words.size() >= 2) {
            const auto before = trim_copy(std::string(code.substr(0, w.offset)));
            const Word& prev = scan.words[scan.words.size() - 2];
            if (before.ends_with(':') &&
                trim_copy(before.substr(0, before.size() - 1)).size() ==
                    prev.offset + prev.text.size())
                last = prev.text;
        }
    }
    const bool ends_with_semicolon = code.back() == ';';

    // A complete statement or block: docs/formatter/macros.md, statement_like.
    if (is_one_of(first, {"begin", "if", "for", "foreach", "while", "do", "repeat", "forever",
                          "case", "casex", "casez", "randcase", "unique", "unique0", "priority",
                          "fork", "assert", "assume", "cover", "wait", "disable"}) &&
        (ends_with_semicolon ||
         (ends_with_word &&
          is_one_of(last, {"end", "endcase", "join", "join_any", "join_none"}))))
        return "statement_like";

    // Ends a statement: the `;` someone's `x = `FOO` lacks.
    if (ends_with_semicolon)
        return "statement_terminator_like";

    // An expression: no `;`, no keyword but the few an operand may hold, and
    // not cut short after an operator.
    if (scan.semicolon)
        return std::nullopt;
    for (const auto& w : scan.words)
        if (w.keyword && !is_one_of(w.text, {"null", "this", "super", "signed", "unsigned"}))
            return std::nullopt;
    if (std::string_view("+-*/%&|^=<>!~?:,.@#").find(code.back()) != std::string_view::npos)
        return std::nullopt;
    return function_like ? "function_like_expr" : "object_like_expr";
}

std::optional<std::string_view> macro_configured_role(const MacroOptions& macros,
                                                      std::string_view name) {
    name = strip_backtick(name);
    if (name.empty())
        return std::nullopt;
    const std::pair<std::string_view, const std::vector<std::string>*> roles[] = {
        {"object_like_expr", &macros.object_like_expr},
        {"function_like_expr", &macros.function_like_expr},
        {"statement_like", &macros.statement_like},
        {"declaration_like", &macros.declaration_like},
        {"control_flow_like", &macros.control_flow_like},
        {"statement_terminator_like", &macros.statement_terminator_like},
        {"block_begin_like", &macros.block_begin_like},
        {"block_end_like", &macros.block_end_like}};
    for (const auto& [role, list] : roles)
        for (const auto& listed : *list)
            if (strip_backtick(listed) == name)
                return role;
    return std::nullopt;
}

bool macro_role_configured(const MacroOptions& macros, std::string_view name) {
    name = strip_backtick(name);
    for (const auto* list :
         {&macros.object_like_expr, &macros.function_like_expr, &macros.statement_like,
          &macros.declaration_like, &macros.control_flow_like, &macros.statement_terminator_like,
          &macros.block_begin_like, &macros.block_end_like, &macros.whitespace_sensitive})
        for (const auto& listed : *list)
            if (strip_backtick(listed) == name)
                return true;
    return false;
}

// ── lazyverilog.toml ──────────────────────────────────────────────────────────

namespace {

/// Past the TOML string starting at @p i (a quote), or npos if unterminated.
size_t skip_toml_string(std::string_view t, size_t i) {
    const char q = t[i];
    const bool multi = t.substr(i, 3) == std::string(3, q);
    if (multi) {
        const size_t end = t.find(std::string(3, q), i + 3);
        return end == std::string_view::npos ? end : end + 3;
    }
    for (++i; i < t.size() && t[i] != q && t[i] != '\n'; ++i)
        if (q == '"' && t[i] == '\\')
            ++i;
    return i < t.size() && t[i] == q ? i + 1 : std::string_view::npos;
}

/// The `]` that closes the array opening at @p open, and the last character
/// before it that is neither space nor comment.  npos when unterminated.
std::pair<size_t, size_t> toml_array_close(std::string_view t, size_t open) {
    int depth = 0;
    size_t last = open;
    for (size_t i = open; i < t.size();) {
        const char c = t[i];
        if (c == '"' || c == '\'') {
            i = skip_toml_string(t, i);
            if (i == std::string_view::npos)
                return {i, i};
            last = i - 1;
            continue;
        }
        if (c == '#') {
            i = t.find('\n', i);
            if (i == std::string_view::npos)
                return {i, i};
            continue;
        }
        if (c == '[')
            ++depth;
        else if (c == ']' && --depth == 0)
            return {i, last};
        if (!std::isspace((unsigned char)c))
            last = i;
        ++i;
    }
    return {std::string_view::npos, std::string_view::npos};
}

std::string_view trim_view(std::string_view s) {
    while (!s.empty() && std::isspace((unsigned char)s.front()))
        s.remove_prefix(1);
    while (!s.empty() && std::isspace((unsigned char)s.back()))
        s.remove_suffix(1);
    return s;
}

/// A `[table]` header line's name without spaces, or "" if @p line is not one.
std::string table_header(std::string_view line) {
    line = trim_view(line);
    if (!line.starts_with('[') || line.starts_with("[["))
        return {};
    const size_t close = line.find(']');
    if (close == std::string_view::npos)
        return {};
    std::string name;
    for (char c : line.substr(1, close - 1))
        if (!std::isspace((unsigned char)c))
            name += c;
    return name;
}

bool lists_name(std::string_view toml, std::string_view role, std::string_view name) {
    try {
        const auto parsed = toml::parse(toml);
        const auto* arr = parsed["format"]["macros"][role].as_array();
        if (!arr)
            return false;
        for (const auto& v : *arr)
            if (auto s = v.value<std::string_view>(); s && *s == name)
                return true;
    } catch (const toml::parse_error&) {
    }
    return false;
}

std::optional<MacroTomlInsertion> find_insertion(std::string_view t, std::string_view role,
                                                 std::string_view name) {
    const std::string quoted = "\"" + std::string(name) + "\"";
    // The file's own line ending.
    const std::string nl = t.find("\r\n") != std::string_view::npos ? "\r\n" : "\n";
    const std::string entry = std::string(role) + " = [" + quoted + "]" + nl;

    // Line starts, walking values that span lines (an array) as one line.
    size_t header_end = std::string_view::npos; // the line after [format.macros]
    for (size_t pos = 0; pos < t.size();) {
        size_t eol = t.find('\n', pos);
        const size_t next = eol == std::string_view::npos ? t.size() : eol + 1;
        const std::string_view line = t.substr(pos, next - pos);
        const std::string header = table_header(line);
        if (!header.empty()) {
            if (header_end != std::string_view::npos)
                break; // the section ended without the key
            if (header == "format.macros")
                header_end = next;
            pos = next;
            continue;
        }
        const size_t eq = line.find('=');
        const std::string_view stripped = trim_view(line);
        if (eq != std::string_view::npos && !stripped.starts_with('#')) {
            std::string key(trim_view(line.substr(0, eq)));
            if (key.size() >= 2 && (key.front() == '"' || key.front() == '\'') &&
                key.back() == key.front())
                key = key.substr(1, key.size() - 2);
            size_t value = pos + eq + 1;
            while (value < t.size() && (t[value] == ' ' || t[value] == '\t'))
                ++value;
            if (value < t.size() && t[value] == '[') {
                const auto [close, last] = toml_array_close(t, value);
                if (close == std::string_view::npos)
                    return std::nullopt;
                if (header_end != std::string_view::npos && key == role) {
                    if (t[last] == '[')
                        return MacroTomlInsertion{last + 1, quoted};
                    if (t[last] == ',')
                        return MacroTomlInsertion{last + 1, " " + quoted + ","};
                    return MacroTomlInsertion{last + 1, ", " + quoted};
                }
                const size_t after = t.find('\n', close);
                pos = after == std::string_view::npos ? t.size() : after + 1;
                continue;
            }
            if (header_end != std::string_view::npos && key == role)
                return std::nullopt; // not an array
        }
        pos = next;
    }
    if (header_end != std::string_view::npos) {
        if (header_end > t.size() || (header_end == t.size() && !t.ends_with('\n')))
            return MacroTomlInsertion{t.size(), nl + entry};
        return MacroTomlInsertion{header_end, entry};
    }
    std::string text;
    if (!t.empty() && !t.ends_with('\n'))
        text += nl;
    if (!t.empty())
        text += nl;
    text += "[format.macros]" + nl + entry;
    return MacroTomlInsertion{t.size(), text};
}

} // namespace

std::optional<MacroTomlInsertion> macro_role_toml_insertion(std::string_view toml,
                                                            std::string_view role,
                                                            std::string_view name) {
    try {
        (void)toml::parse(toml);
    } catch (const toml::parse_error&) {
        return std::nullopt;
    }
    auto ins = find_insertion(toml, role, name);
    if (!ins)
        return std::nullopt;
    // The scan above reads TOML loosely; the parse is what says the edit did
    // what it should (a table spelled as dotted keys or inline fails here).
    std::string after(toml.substr(0, ins->offset));
    after += ins->text;
    after += toml.substr(ins->offset);
    if (!lists_name(after, role, name))
        return std::nullopt;
    return ins;
}

// ── The code action ───────────────────────────────────────────────────────────

namespace {

/// Whether @p offset of SystemVerilog @p text is inside a comment.
bool in_comment(std::string_view text, size_t offset) {
    for (size_t i = 0; i < offset && i < text.size(); ++i) {
        if (text[i] == '"') {
            for (++i; i < text.size() && text[i] != '"' && text[i] != '\n'; ++i)
                if (text[i] == '\\')
                    ++i;
        } else if (text.substr(i, 2) == "//") {
            const size_t eol = text.find('\n', i);
            if (eol == std::string_view::npos || eol >= offset)
                return true;
            i = eol;
        } else if (text.substr(i, 2) == "/*") {
            const size_t close = text.find("*/", i + 2);
            if (close == std::string_view::npos || close + 2 > offset)
                return true;
            i = close + 1;
        }
    }
    return false;
}

} // namespace

std::optional<CodeAction> macro_role_code_action(const Analyzer& analyzer, const Config& config,
                                                 const DocumentState& state,
                                                 const std::string& uri, int line, int col) {
    const std::string& text = state.text;
    // The macro usage under the cursor: on its backtick, inside its name, or
    // just past it.
    size_t at = lsp_position_to_byte_offset(text, line, col);
    if (at < text.size() && text[at] == '`')
        ++at;
    size_t begin = std::min(at, text.size());
    while (begin > 0 && is_ident_char(text[begin - 1]))
        --begin;
    size_t end = begin;
    while (end < text.size() && is_ident_char(text[end]))
        ++end;
    if (begin == end || begin == 0 || text[begin - 1] != '`' || !is_ident_start(text[begin]))
        return std::nullopt;
    const std::string name = text.substr(begin, end - begin);
    if (in_comment(text, begin))
        return std::nullopt;

    // Listed in a role already, built-in or the user's, or flagged
    // whitespace_sensitive: that flag says the user decided how the formatter
    // must treat it, so proposing a role on top would second-guess them.
    // A define written over several lines is not refused for that alone.  The
    // formatter does keep that define's usages in its own file as written
    // (MacroPass), but freezing and the role are independent -- a frozen usage
    // is still placed by its role -- so the role still helps, and every other
    // file's usages are not frozen at all.
    if (macro_role_configured(config.format.macros, name))
        return std::nullopt;

    // The project whose lazyverilog.toml governs the file, decided as
    // config_for() decides it: a file in no project, or in an implicit one, is
    // served no config, so it gets no action -- never create a project by side
    // effect.
    const auto inputs = analyzer.parse_inputs();
    if (!inputs || !inputs->has_resolver())
        return std::nullopt;
    const std::string path =
        state.normalized_path.empty() ? path_from_file_uri(uri) : state.normalized_path;
    const auto info = inputs->project_info_for(path);
    if (!info || info->implicit || info->source_root.empty())
        return std::nullopt;
    const std::string root_key = info->source_root.string();

    // Every definition the file sees or its project holds must map to the same
    // role.  The live tree for this buffer (its own defines and its includes'),
    // the other open buffers' indexes, then the project's macros in the
    // published snapshot (ProjectIndexSnapshot::project_macros(), cached per
    // root): no AST walk, no merge.
    std::optional<std::string_view> role;
    bool found = false;
    bool agree = true;
    const auto take = [&](std::string_view body, bool function_like) {
        const auto r = macro_role_for_body(body, function_like, config.format.macros);
        if (!r || (found && r != role))
            agree = false;
        role = r;
        found = true;
    };
    if (state.tree) {
        const auto& sm = state.tree->sourceManager();
        for (const auto* def : state.tree->getDefinedMacros()) {
            if (def && def->name.valueText() == name && def->name.location().valid() &&
                sm.isFileLoc(def->name.location()))
                take(macro_body_text(*def), def->formalArguments != nullptr);
        }
    }
    const auto project_of = [&](const std::string& file) {
        return inputs->project_root_for(file).string();
    };
    // Files read live above: their published shards may be a keystroke old.
    std::set<std::string> live_paths{path};
    if (const auto open = analyzer.opened_file_index_shards(uri)) {
        for (const auto& shard : *open) {
            if (!shard.index || !shard.state)
                continue;
            const std::string& open_path = shard.state->normalized_path;
            live_paths.insert(open_path);
            if (project_of(open_path) != root_key)
                continue;
            for (const auto& mac : shard.index->macros)
                if (mac.name == name && mac.line > 0)
                    take(mac.body, mac.is_function_like);
        }
    }
    if (const auto snapshot = analyzer.project_index_snapshot()) {
        const auto macros =
            snapshot->project_macros(root_key, inputs->root_generation(), project_of);
        // One entry per name: a binary search says whether any shard defines it
        // before the shards are read for every definition.
        const auto& by_name = macros->order->by_name;
        const auto it = std::lower_bound(
            by_name.begin(), by_name.end(), name,
            [&](uint32_t i, const std::string& n) { return macros->in_order[i]->name < n; });
        // The scan is linear in the project's macro entries (an includer's
        // shard repeats its headers' macros), but runs only for a name the
        // project defines and no role lists: built-in names returned above.
        // If it shows up in profiles, keep a per-name "bodies agree" bit in
        // the cached ProjectMacros instead.
        if (it != by_name.end() && macros->in_order[*it]->name == name) {
            for (const auto& index : macros->shards) {
                for (const auto& mac : index->macros) {
                    if (mac.name != name || mac.line <= 0)
                        continue;
                    const auto from = index->source_uri(mac.file_id);
                    if (!from.empty() &&
                        live_paths.contains(
                            normalize_filesystem_path(path_from_file_uri(from)).string()))
                        continue;
                    take(mac.body, mac.is_function_like);
                }
            }
        }
    }
    if (!found || !agree || !role)
        return std::nullopt;

    // Only now the file: an undefined or ambiguous macro reads nothing.
    const auto toml_path = info->source_root / ProjectRootResolver::kMarker;
    const auto toml_text = read_file_text_optional(toml_path);
    if (!toml_text)
        return std::nullopt;
    const auto ins = macro_role_toml_insertion(*toml_text, *role, name);
    if (!ins)
        return std::nullopt;
    const std::string_view head = std::string_view(*toml_text).substr(0, ins->offset);
    const size_t nl = head.rfind('\n');
    const size_t line_start = nl == std::string_view::npos ? 0 : nl + 1;
    const lsPosition pos((int)std::count(head.begin(), head.end(), '\n'),
                         lsp_column_from_byte_offset(*toml_text, line_start, ins->offset));

    lsTextEdit edit;
    edit.range.start = pos;
    edit.range.end = pos;
    edit.newText = ins->text;
    lsWorkspaceEdit we;
    we.changes = std::map<std::string, std::vector<lsTextEdit>>{};
    (*we.changes)[uri_from_path(toml_path)] = {edit};

    CodeAction action;
    action.title = valid_utf8("Register " + name + " as " + std::string(*role) + " in " +
                              ProjectRootResolver::kMarker);
    action.kind = optional<std::string>(std::string("refactor.rewrite"));
    action.edit = optional<lsWorkspaceEdit>(we);
    // Run by the client after the edit: the server never sees the toml buffer,
    // and an edited but unsaved toml neither reloads the config nor reaches
    // the next action, which is computed from the file on disk -- a second
    // accept would add [format.macros] twice.  The client saves the toml when
    // its buffer is now exactly @p after (so it had no unsaved changes) and
    // otherwise asks the user to.  Neovim: lua/lazyverilog/init.lua; VS Code:
    // vscode/src/commands.ts.  The server's own handler does nothing.
    std::string after = toml_text->substr(0, ins->offset);
    after += ins->text;
    after += toml_text->substr(ins->offset);
    lsCommandWithAny cmd;
    cmd.title = action.title;
    cmd.command = "lazyverilog.macroRoleRegistered";
    lsp::Any uri_arg, text_arg;
    uri_arg.SetJsonString(json_quoted(uri_from_path(toml_path)), lsp::Any::kUnKnown);
    text_arg.SetJsonString(json_quoted(valid_utf8(after)), lsp::Any::kUnKnown);
    cmd.arguments = optional<std::vector<lsp::Any>>({uri_arg, text_arg});
    action.command = optional<lsCommandWithAny>(cmd);
    return action;
}
