#include "autofunc.hpp"
#include "../callee_name.hpp"
#include "../string_utils.hpp"
#include "formatter_token.hpp"
#include <algorithm>
#include <map>
#include <optional>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>
#include <span>
#include <string_view>

using namespace slang;
using namespace slang::syntax;
using slang::parsing::Token;
using slang::parsing::TokenKind;
using slang::parsing::TriviaKind;

namespace {

// ── The call at the cursor, and what stands around it ────────────────────────

bool is_item(const SyntaxNode& node) {
    return StatementSyntax::isKind(node.kind) || MemberSyntax::isKind(node.kind);
}

/// Where the text of the file has what its tree holds.  Of what a macro makes,
/// that is where the macro is used.
class Written {
  public:
    explicit Written(const DocumentState& state)
        : sm_(state.tree->sourceManager()), own_(state.tree->getSourceBufferIds()),
          text_(state.text) {}

    size_t begin(const Token& token) const {
        auto at = token.location();
        while (sm_.isMacroLoc(at))
            at = sm_.isMacroArgLoc(at) ? sm_.getOriginalLoc(at) : sm_.getExpansionLoc(at);
        return offset(at);
    }
    size_t end(const Token& token) const {
        auto at = token.location() + token.rawText().size();
        while (sm_.isMacroLoc(at))
            at = sm_.isMacroArgLoc(at) ? sm_.getOriginalLoc(at) : sm_.getExpansionRange(at).end();
        return offset(at);
    }
    /// Whether the file has @p token itself: it is not missing, and neither a
    /// macro nor an included file has it.
    bool has(const Token& token) const {
        return token && !token.isMissing() && !token.rawText().empty() &&
               text_.substr(begin(token)).starts_with(token.rawText());
    }
    std::string_view between(size_t from, size_t to) const {
        return text_.substr(from, std::max(from, to) - from);
    }

  private:
    size_t offset(SourceLocation at) const {
        return std::ranges::find(own_, at.buffer()) == own_.end()
                   ? text_.size()
                   : std::min(at.offset(), text_.size());
    }

    const SourceManager& sm_;
    const std::span<const BufferID> own_;
    const std::string_view text_;
};

/// `f(...)`, or `f` alone as a statement.
struct Call {
    Token name;
    const SyntaxNode* node{nullptr};
    const ArgumentListSyntax* arguments{nullptr};
    /// The first token after it that is there.
    Token next;
};

/// Finds the call whose name is at an offset.
struct CallFinder : public SyntaxVisitor<CallFinder> {
    const Written& written;
    const size_t at;
    Call call;

    CallFinder(const Written& written, size_t at) : written(written), at(at) {}

    bool is_at(const Token& name) const {
        return !call.node && written.has(name) && written.begin(name) <= at &&
               at <= written.end(name);
    }
    void handle(const InvocationExpressionSyntax& node) {
        const auto name = callee_name(*node.left);
        if (node.arguments && is_at(name))
            call = {name, &node, node.arguments, {}};
        else
            visitDefault(node);
    }
    void handle(const ExpressionStatementSyntax& node) {
        const auto name = callee_name(*node.expr);
        if (is_at(name))
            call = {name, node.expr, nullptr, {}};
        visitDefault(node);
    }
    void visitToken(Token token) {
        if (call.node && !call.next && !token.isMissing())
            call.next = token;
    }
};

/// The tokens of the statement or declaration around a call, as far as they
/// stand on its side of the statements in it: `if (f(x))` without what it guards.
struct ItemTokens {
    const Written& written;
    const Token& call;
    Token first, last;
    bool past_call{false}, ended{false};

    void collect(const SyntaxNode& node) {
        for (size_t i = 0; i < node.getChildCount() && !ended; ++i) {
            const auto* child = node.childNode(i);
            if (!child)
                add(node.childToken(i));
            else if (!is_item(*child))
                collect(*child);
            else if (past_call)
                ended = true;
            else
                first = last = {};
        }
    }
    void add(const Token& token) {
        if (!token || token.isMissing())
            return;
        if (!first)
            first = token;
        last = token;
        past_call |= token == call;
    }
};

/// Whether the `;` of the statement that @p node ends is missing.
bool lacks_semicolon(const SyntaxNode* node) {
    for (const SyntaxNode* parent = node->parent; parent; node = parent, parent = parent->parent) {
        const size_t last = parent->getChildCount() - 1;
        if (const auto token = parent->childToken(last))
            return token.kind == TokenKind::Semicolon && token.isMissing();
        if (parent->childNode(last) != node)
            return false;
    }
    return false;
}

// ── The arguments it has ─────────────────────────────────────────────────────

struct Argument {
    std::string value;
    /// Comments before it, and behind it on its line; see comment_in().
    std::string before, behind;
};

/// What is not a comment or a blank at the ends of @p text: where it begins and
/// ends, both the size of the text when there is nothing else.
std::pair<size_t, size_t> code_in(std::string_view text) {
    size_t begin = text.size(), end = text.size();
    for (size_t i = 0, next; i < text.size(); i = next) {
        next = i + 1;
        if (std::string_view(" \t\r\n").find(text[i]) != std::string_view::npos)
            continue;
        const auto to = [&](std::string_view closer, size_t from) {
            const auto at = text.find(closer, from);
            return at == text.npos ? text.size() : at + closer.size();
        };
        if (text.substr(i, 2) == "//") {
            next = to("\n", i);
            continue;
        }
        if (text.substr(i, 2) == "/*") {
            next = to("*/", i + 2);
            continue;
        }
        if (text[i] == '"')
            while (next < text.size() && text[next++] != '"')
                next += text[next - 1] == '\\';
        next = std::min(next, text.size());
        begin = std::min(begin, i);
        end = next;
    }
    return {begin, end};
}

/// The comments in @p text, which has nothing else; with a line's end behind
/// them if there is one, as a `//` comment needs it.
std::string comment_in(std::string_view text) {
    constexpr const char* kBlank = " \t\r\n";
    const auto first = text.find_first_not_of(kBlank);
    if (first == text.npos)
        return {};
    const auto last = text.find_last_not_of(kBlank) + 1;
    std::string comment(text.substr(first, last - first));
    if (text.find('\n', last) != text.npos)
        comment += '\n';
    return comment;
}

/// What the parser makes of the text of a call's arguments.
struct ArgumentTokens : public SyntaxVisitor<ArgumentTokens> {
    /// No directive between them but macros, and nothing it had to skip.
    bool plain{true};
    Token last; ///< that is there
    void visitToken(Token token) {
        for (const auto& trivia : token.trivia())
            plain &= trivia.kind != TriviaKind::SkippedTokens &&
                     trivia.kind != TriviaKind::SkippedSyntax &&
                     trivia.kind != TriviaKind::DisabledText &&
                     (trivia.kind != TriviaKind::Directive ||
                      trivia.syntax()->kind == SyntaxKind::MacroUsage);
        if (!token.isMissing() && token.kind != TokenKind::Placeholder)
            last = token;
    }
};

struct Arguments {
    std::map<std::string, Argument> by_formal;
    size_t end{0}; ///< of the list in the text
};

/// The arguments of @p call, or nothing when one cannot be told or has no
/// formal: it would be lost.
std::optional<Arguments> arguments_of(const Call& call, const std::vector<std::string>& formals,
                                      const Written& written) {
    Arguments result{{}, written.end(call.name)};
    if (!call.arguments)
        return result;
    const auto& list = *call.arguments;
    const bool closed = !list.closeParen.isMissing();
    ArgumentTokens tokens;
    list.visit(tokens);
    const auto end_of_arguments = tokens.last;
    if (!closed && call.next)
        tokens.visitToken(call.next); // the list ends where the parser gave up
    if (!tokens.plain || !written.has(list.openParen) || !written.has(end_of_arguments))
        return std::nullopt;
    result.end = written.end(end_of_arguments);

    // What is between two arguments, without the comma, is comments: those on the
    // line of the first are its own.
    Argument none;
    Argument* previous = &none;
    const auto behind = [&](std::string_view text) {
        const auto comment = comment_in(text);
        if (!comment.empty() && !previous->behind.empty() && previous->behind.back() != '\n')
            previous->behind += ' ';
        previous->behind += comment;
    };
    size_t from = written.end(list.openParen);
    size_t position = 0;
    const size_t children = list.parameters.getChildCount();
    for (size_t i = 0; i < std::max<size_t>(children, 1); ++i) {
        // None is there for `f()`, nor for an unknown macro in it.
        const auto child = children == 0
                               ? ConstTokenOrSyntax(static_cast<const SyntaxNode*>(nullptr))
                               : list.parameters.getChild(i);
        if (child.isToken()) {
            from = written.end(child.token());
            continue;
        }
        const auto comma = i + 1 < children ? list.parameters.getChild(i + 1).token() : Token{};
        if (comma && !written.has(comma))
            return std::nullopt;
        const auto to = comma ? written.begin(comma)
                              : result.end - (closed ? list.closeParen.rawText().size() : 0);
        const auto text = written.between(from, to);
        const auto [begin, end] = code_in(text);
        if (begin == end && children <= 1) {
            behind(text);
            break;
        }
        const auto* named = child.node() ? child.node()->as_if<NamedArgumentSyntax>() : nullptr;
        const auto formal = named                       ? std::string(named->name.valueText())
                            : position < formals.size() ? formals[position++]
                                                        : std::string{};
        if (std::ranges::find(formals, formal) == formals.end() ||
            result.by_formal.contains(formal))
            return std::nullopt;

        // On the line of the comma before it, a comment is of the argument there.
        const auto eol = previous == &none ? text.npos : text.substr(0, begin).find('\n');
        const size_t own = eol == text.npos ? 0 : eol + 1;
        behind(text.substr(0, own));
        previous = &result.by_formal[formal];
        previous->before = comment_in(text.substr(own, begin - own));
        if (!named) {
            previous->value = text.substr(begin, end - begin);
        } else if (named->openParen && !named->openParen.isMissing()) {
            const bool ends = !named->closeParen.isMissing();
            if (!written.has(named->openParen) || (ends && !written.has(named->closeParen)))
                return std::nullopt;
            const auto open = written.end(named->openParen);
            const auto value =
                written.between(open, ends ? written.begin(named->closeParen) : result.end);
            const auto [value_begin, value_end] = code_in(value);
            previous->before += comment_in(value.substr(0, value_begin));
            previous->value = value.substr(value_begin, value_end - value_begin);
            behind(value.substr(value_end));
        }
        behind(text.substr(end));
    }
    if (!none.behind.empty())
        return std::nullopt; // a comment and no argument
    return result;
}

} // namespace

// ── Find function/task ports via AST walk ─────────────────────────────────────

struct FuncPortFinder : public SyntaxVisitor<FuncPortFinder> {
    std::string target_name;
    std::optional<std::vector<std::string>> ports;

    explicit FuncPortFinder(const std::string& name) : target_name(name) {}

    void handle(const FunctionDeclarationSyntax& node) {
        if (ports) { visitDefault(node); return; }
        if (!node.prototype) { visitDefault(node); return; }
        std::string name = std::string(node.prototype->name->getFirstToken().valueText());
        if (name != target_name) { visitDefault(node); return; }

        std::vector<std::string> port_names;
        if (node.prototype->portList) {
            // Walk the port list for FunctionPortSyntax
            struct PortCollector : public SyntaxVisitor<PortCollector> {
                std::vector<std::string>& out;
                explicit PortCollector(std::vector<std::string>& o) : out(o) {}
                void handle(const FunctionPortSyntax& p) {
                    if (p.declarator) {
                        std::string pname = std::string(p.declarator->name.valueText());
                        if (!pname.empty()) out.push_back(pname);
                    }
                    visitDefault(p);
                }
            } pc(port_names);
            node.prototype->portList->visit(pc);
        }
        ports = std::move(port_names);
        visitDefault(node);
    }
};

static std::optional<std::vector<std::string>> find_func_or_task_ports(
    const Analyzer& analyzer, const std::string& symbol_name)
{
    std::optional<std::vector<std::string>> result;
    analyzer.for_each_state([&](const std::string&, const std::shared_ptr<const DocumentState>& state) {
        if (result || !state || !state->tree) return;
        FuncPortFinder finder(symbol_name);
        state->tree->root().visit(finder);
        if (finder.ports)
            result = std::move(finder.ports);
    });
    return result;
}

// ── Generate function call text ───────────────────────────────────────────────

// The line breaks are the ones `[format.function_call].layout` itself writes,
// because the formatter keeps a break the text already has (a break after `(`
// stays with no column limit).  "block": a break after `(`, one argument per
// line one level in, `)` on its own line.  "hanging": the first argument on the
// `(` line, the rest aligned after the `(`, `)` after the last.
static std::string generate_func_call(const std::string& name,
                                      const std::vector<std::string>& ports,
                                      const std::string& indent, size_t call_col,
                                      const std::map<std::string, Argument>& arguments,
                                      const AutoFuncOptions& options, const FunctionOptions& call) {
    const bool hanging = call.layout == "hanging";
    const size_t indent_size = std::max(1, options.indent_size);
    const std::string line_break =
        "\n" + std::string(hanging ? call_col + name.size() + 1
                                   : (indent.size() / indent_size + 1) * indent_size,
                           ' ');
    std::string out = name + "(";
    for (size_t i = 0; i < ports.size(); ++i) {
        if (i > 0 || !hanging)
            out += line_break;
        const auto it = arguments.find(ports[i]);
        const Argument written = it != arguments.end() ? it->second : Argument{};
        const auto& value = written.value.empty() ? ports[i] : written.value;
        out += written.before;
        if (!written.before.empty())
            out += written.before.back() == '\n' ? line_break.substr(1) : " ";
        out += options.use_named_arguments ? "." + ports[i] + "(" + value + ")" : value;
        if (i + 1 < ports.size())
            out += ',';
        if (!written.behind.empty())
            out += ' ' + written.behind;
        if (written.behind.ends_with('\n') && (i + 1 < ports.size() || !hanging))
            out.pop_back(); // a break follows
    }
    if (!hanging)
        out += "\n" + indent;
    return out + ")";
}

// ── Main autofunc entry point ─────────────────────────────────────────────────

std::optional<AutoFuncCall> autofunc(const Analyzer& analyzer, const DocumentState& state, int line,
                                     int col, const AutoFuncOptions& options,
                                     const FunctionOptions& call_format) {
    if (!state.tree)
        return std::nullopt;
    const std::string& text = state.text;
    const Written written(state);
    CallFinder finder(written, lsp_position_to_byte_offset(text, line, col));
    state.tree->root().visit(finder);
    const Call& call = finder.call;
    // A constructor is not found by its name.
    if (!call.node || call.name.kind == TokenKind::NewKeyword)
        return std::nullopt;

    const std::string name(call.name.rawText());
    const auto formals = find_func_or_task_ports(analyzer, std::string(call.name.valueText()));
    if (!formals || formals->empty())
        return std::nullopt;
    const auto arguments = arguments_of(call, *formals, written);
    if (!arguments)
        return std::nullopt;

    AutoFuncCall result;
    result.begin = written.begin(call.name);
    result.end = arguments->end;
    const size_t bol = result.begin == 0 ? 0 : text.rfind('\n', result.begin - 1) + 1;
    const auto indent = text.substr(bol, text.find_first_not_of(" \t", bol) - bol);
    result.text = generate_func_call(name, *formals, indent,
                                     svfmt::text_columns(written.between(bol, result.begin)),
                                     arguments->by_formal, options, call_format);
    if (lacks_semicolon(call.node))
        result.text += ';';

    const SyntaxNode* item = call.node;
    while (item->parent && !is_item(*item))
        item = item->parent;
    ItemTokens around{written, call.name, {}, {}};
    around.collect(*item);
    result.item_begin = std::min(result.begin, written.begin(around.first));
    result.item_end = std::max(result.end, written.end(around.last));
    return result;
}
