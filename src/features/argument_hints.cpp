#include "argument_hints.hpp"

#include "../dynamic_file_index.hpp"
#include "../formal_arguments.hpp"
#include "../lsp_position.hpp"
#include "../syntax_index_shared.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <optional>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <string>
#include <string_view>
#include <utility>

using namespace slang;
using namespace slang::syntax;

namespace {

/// The longest name shown whole; a longer one ends in an ellipsis.
constexpr size_t kMaxNameLength = 24;

using Position = std::pair<int, int>; // 0-based line and LSP column

struct Argument {
    const ExpressionSyntax* value{nullptr}; ///< null for a skipped one: `f(a, , c)`
    std::string name;                       ///< of `.name(...)`; empty when positional
    Position at;                            ///< of a positional one
};

struct Call {
    Position callee;
    std::vector<Argument> arguments;
};

const ExpressionSyntax* plain_expression(const PropertyExprSyntax& expr) {
    const auto* property = expr.as_if<SimplePropertyExprSyntax>();
    const auto* sequence = property ? property->expr->as_if<SimpleSequenceExprSyntax>() : nullptr;
    return sequence && !sequence->repetition ? sequence->expr.get() : nullptr;
}

/// The token that names what a call calls, or an empty one.
parsing::Token callee_name(const ExpressionSyntax& callee) {
    if (const auto* name = callee.as_if<IdentifierNameSyntax>())
        return name->identifier;
    if (const auto* member = callee.as_if<MemberAccessExpressionSyntax>())
        return member->name;
    if (const auto* scoped = callee.as_if<ScopedNameSyntax>())
        return scoped->right ? callee_name(*scoped->right) : parsing::Token{};
    if (callee.kind == SyntaxKind::ConstructorName)
        return callee.as<KeywordNameSyntax>().keyword;
    return {};
}

/// Whether @p callee may be `queue.insert(index, item)`, the one built-in method
/// of an array with two arguments.  The type found for `queue` is that of its
/// elements, whose class can have an `insert` too (uvm_queue has).
bool may_be_queue_insert(const ExpressionSyntax& callee) {
    const SyntaxNode* object = nullptr;
    if (const auto* member = callee.as_if<MemberAccessExpressionSyntax>())
        object = member->left;
    else if (const auto* scoped = callee.as_if<ScopedNameSyntax>())
        object = scoped->separator.kind == parsing::TokenKind::Dot ? scoped->left.get() : nullptr;
    return object && callee_name(callee).valueText() == "insert" &&
           object->kind != SyntaxKind::ThisHandle && object->kind != SyntaxKind::SuperHandle;
}

/// The last name of @p expr, a class or a scope: `box` of `pkg::box #(int)`.
std::string_view scope_name(const SyntaxNode& expr) {
    if (const auto* name = expr.as_if<IdentifierNameSyntax>())
        return name->identifier.valueText();
    if (const auto* cls = expr.as_if<ClassNameSyntax>())
        return cls->identifier.valueText();
    if (const auto* scoped = expr.as_if<ScopedNameSyntax>())
        return scope_name(*scoped->right);
    return {};
}

/// Whether @p callee is a call every UVM user writes daily and reads without
/// help, in the same shape each time: config_db, resource_db and the reports.
/// Its names would be most of the hints of an agent.
bool is_known_by_heart(const ExpressionSyntax& callee) {
    const auto name = callee_name(callee).valueText();
    if (name == "uvm_report" || name.starts_with("uvm_report_"))
        return true;
    const auto* scoped = callee.as_if<ScopedNameSyntax>();
    if (!scoped || scoped->separator.kind != parsing::TokenKind::DoubleColon)
        return false;
    const auto cls = scope_name(*scoped->left);
    return cls == "uvm_config_db" || cls == "uvm_resource_db" || cls == "uvm_config_int" ||
           cls == "uvm_config_string" || cls == "uvm_config_object" || cls == "uvm_config_wrapper";
}

/// Whether @p call randomizes the object of the class it is written in, or
/// variables: `randomize()`, `this.randomize()`, `std::randomize(x)`.
bool randomizes_own_scope(const ExpressionSyntax& call) {
    const auto* invocation = call.as_if<InvocationExpressionSyntax>();
    const ExpressionSyntax& callee = invocation ? *invocation->left : call;
    if (callee.kind == SyntaxKind::IdentifierName)
        return true;
    const SyntaxNode* object = nullptr;
    if (const auto* member = callee.as_if<MemberAccessExpressionSyntax>())
        object = member->left;
    else if (const auto* scoped = callee.as_if<ScopedNameSyntax>())
        object = scoped->left;
    return object &&
           (object->kind == SyntaxKind::ThisHandle || scope_name(*object) == "std");
}

/// Collects the calls of the classes of one file that could show a hint.
struct CallCollector : public SyntaxVisitor<CallCollector> {
    const SourceManager& sm;
    const BufferID file;
    const int first_line;
    const int last_line;
    const bool has_classes;
    int class_depth{0};
    int object_depth{0}; ///< inside `object.randomize() with { }`
    std::vector<Call> calls;

    CallCollector(const SourceManager& sm, BufferID file, int first_line, int last_line,
                  bool has_classes)
        : sm(sm), file(file), first_line(first_line), last_line(last_line),
          has_classes(has_classes) {}

    std::optional<Position> position(SourceLocation location) const {
        if (!location.valid() || location.buffer() != file)
            return std::nullopt;
        return Position{(int)sm.getFileLineNumber(location) - 1, lsp_column(sm, location)};
    }

    /// Where the file being edited says what is at @p location: `WIDTH for a
    /// token of its body, and an argument of a macro where it is written.
    SourceLocation written_at(SourceLocation location) const {
        while (sm.isMacroLoc(location))
            location = sm.isMacroArgLoc(location) ? sm.getOriginalLoc(location)
                                                  : sm.getExpansionLoc(location);
        return location;
    }

    /// Whether a macro's body wrote what is at @p location.
    bool written_by_macro(SourceLocation location) const {
        while (sm.isMacroArgLoc(location))
            location = sm.getOriginalLoc(location);
        return sm.isMacroLoc(location);
    }

    /// Whether @p node has a line in the range asked for; true when unsure.
    bool in_range(const SyntaxNode& node) const {
        const auto range = node.sourceRange();
        if (!range.start().valid() || !range.end().valid())
            return true;
        const auto start = written_at(range.start()), end = written_at(range.end());
        if (start.buffer() != file || end.buffer() != file)
            return start.buffer() != end.buffer(); // all of it in an included file
        return (int)sm.getFileLineNumber(start) - 1 <= last_line &&
               (int)sm.getFileLineNumber(end) - 1 >= first_line;
    }

    void handle(const ModuleDeclarationSyntax& node) {
        // RTL has calls too, but its hints are the ports.
        if ((has_classes || node.kind == SyntaxKind::PackageDeclaration) && in_range(node))
            visitDefault(node);
    }

    void handle(const ClassDeclarationSyntax& node) {
        if (!in_range(node))
            return;
        ++class_depth;
        visitDefault(node);
        --class_depth;
    }

    void handle(const FunctionDeclarationSyntax& node) {
        // `task C::run()` written outside C is C's code.
        const auto* scoped = node.prototype->name->as_if<ScopedNameSyntax>();
        const bool in_class = class_depth > 0 || scoped;
        if (!in_class || !in_range(node))
            return;
        ++class_depth;
        visitDefault(node);
        --class_depth;
    }

    void handle(const InvocationExpressionSyntax& node) {
        // A name in an inline constraint is the object's before it is this
        // class's (LRM 18.7), unless `local::` says otherwise.
        const bool objects = object_depth > 0 && node.getFirstToken().kind !=
                                                     parsing::TokenKind::LocalKeyword;
        if (node.arguments && !objects && !may_be_queue_insert(*node.left) &&
            !is_known_by_heart(*node.left))
            add(callee_name(*node.left), *node.arguments);
        visitDefault(node);
    }

    void handle(const ArrayOrRandomizeMethodExpressionSyntax& node) {
        node.method->visit(*this);
        if (node.args)
            node.args->visit(*this);
        if (!node.constraints)
            return;
        const int objects = randomizes_own_scope(*node.method) ? 0 : 1;
        object_depth += objects;
        node.constraints->visit(*this);
        object_depth -= objects;
    }

    void handle(const NewClassExpressionSyntax& node) {
        if (node.argList)
            add(node.scopedNew->getLastToken(), *node.argList);
        visitDefault(node);
    }

    void add(const parsing::Token& name, const ArgumentListSyntax& list) {
        // An unclosed list has taken in what follows the call being typed.
        if (class_depth == 0 || !name || name.isMissing() || list.closeParen.isMissing())
            return;
        if (written_by_macro(name.location()))
            return;
        const auto callee = position(written_at(name.location()));
        if (!callee)
            return;

        Call call{.callee = *callee, .arguments = {}};
        bool wanted = false;
        auto last = *callee;
        parsing::Token comma;
        for (size_t i = 0; i < list.parameters.getChildCount(); ++i) {
            const auto element = list.parameters.getChild(i);
            if (element.isToken()) {
                comma = element.token();
                continue;
            }
            const auto* argument = element.node();
            if (const auto* named = argument->as_if<NamedArgumentSyntax>()) {
                call.arguments.push_back({.name = std::string(named->name.valueText()), .at = {}});
                continue;
            }
            const auto* ordered = argument->as_if<OrderedArgumentSyntax>();
            if (!ordered) {
                call.arguments.push_back({});
                continue;
            }
            const auto* value = plain_expression(*ordered->expr);
            const auto first = ordered->getFirstToken();
            if (!value || !first || first.isMissing())
                return;
            // In order, or a macro wrote the call around its arguments: `F(1, 2)`
            // of `RUN(go), or two arguments that are one `PAIR.
            const auto start = position(written_at(first.location()));
            if (!start || *start <= last)
                return;
            last = *start;
            // `MORE that expands to `, b` starts with the comma, not with b.
            if (comma && written_by_macro(comma.location()))
                return;
            wanted |= start->first >= first_line && start->first <= last_line;
            call.arguments.push_back({.value = value, .name = {}, .at = *start});
        }
        // One argument is what the callee's name is about: `start(seqr)`.
        if (wanted && call.arguments.size() > 1)
            calls.push_back(std::move(call));
    }
};

/// The name an argument goes by: `addr` of `m_cfg.addr[3:0]`, `get_name` of
/// `rhs.get_name()`; empty for an expression without one.
std::string_view name_of(const ExpressionSyntax& expr) {
    switch (expr.kind) {
    case SyntaxKind::IdentifierName:
        return expr.as<IdentifierNameSyntax>().identifier.valueText();
    case SyntaxKind::IdentifierSelectName:
        return expr.as<IdentifierSelectNameSyntax>().identifier.valueText();
    case SyntaxKind::ScopedName:
        return name_of(*expr.as<ScopedNameSyntax>().right);
    case SyntaxKind::MemberAccessExpression:
        return expr.as<MemberAccessExpressionSyntax>().name.valueText();
    case SyntaxKind::ElementSelectExpression:
        return name_of(*expr.as<ElementSelectExpressionSyntax>().left);
    case SyntaxKind::ParenthesizedExpression:
        return name_of(*expr.as<ParenthesizedExpressionSyntax>().expression);
    case SyntaxKind::InvocationExpression:
        return name_of(*expr.as<InvocationExpressionSyntax>().left);
    case SyntaxKind::CastExpression:
        return name_of(*expr.as<CastExpressionSyntax>().right);
    case SyntaxKind::SignedCastExpression:
        return name_of(*expr.as<SignedCastExpressionSyntax>().inner);
    default:
        return {};
    }
}

/// The words of a `snake_case` name in lower case.
std::vector<std::string> words_of(std::string_view name) {
    std::vector<std::string> words(1);
    for (const char c : name) {
        if (c != '_')
            words.back() += (char)std::tolower((unsigned char)c);
        else if (!words.back().empty())
            words.emplace_back();
    }
    if (words.back().empty())
        words.pop_back();
    return words;
}

/// Whether @p argument spells @p formal: the same words next to each other,
/// however they are joined.  `m_reg_addr` and `RegAddr` say `reg_addr`.
bool says_name(std::string_view argument, std::string_view formal) {
    std::string wanted;
    for (const auto& word : words_of(formal))
        wanted += word;
    const auto words = words_of(argument);
    for (size_t from = 0; from < words.size(); ++from) {
        std::string run;
        for (size_t i = from; i < words.size() && run.size() < wanted.size(); ++i)
            run += words[i];
        if (!wanted.empty() && run == wanted)
            return true;
    }
    return false;
}

/// `a`, `x1`, `_`: a formal whose name tells nothing.
bool is_placeholder(std::string_view formal) {
    const auto words = words_of(formal);
    return words.empty() ||
           (words.size() == 1 && std::all_of(words[0].begin() + 1, words[0].end(), [](char c) {
                return std::isdigit((unsigned char)c);
            }));
}

/// `"drv"`, `{name, "_drv"}`, `$sformatf("drv%0d", i)`.
bool is_text(const ExpressionSyntax& expr) {
    if (expr.kind == SyntaxKind::StringLiteralExpression)
        return true;
    if (const auto* concat = expr.as_if<ConcatenationExpressionSyntax>()) {
        // GCC rejects the standard algorithms over slang's separated lists.
        for (const auto* part : concat->expressions)
            if (part && is_text(*part))
                return true;
        return false;
    }
    const auto* call = expr.as_if<InvocationExpressionSyntax>();
    return call && call->left->getFirstToken().valueText() == "$sformatf";
}

/// Whether the reader sees what @p value is without the formal's name.
bool speaks_for_itself(const ExpressionSyntax& value, const std::string& formal) {
    if (value.kind == SyntaxKind::ThisHandle || is_placeholder(formal))
        return true;
    // The two arguments of every UVM constructor and `create`.
    if (formal == "name" && is_text(value))
        return true;
    // The component a `create` or a config_db call is relative to.
    if ((formal == "parent" || formal == "cntxt") &&
        value.kind == SyntaxKind::NullLiteralExpression)
        return true;
    // UVM_HEX, UVM_NONE: a constant whose name is its meaning.
    const auto name = name_of(value);
    return name.starts_with("UVM_") || says_name(name, formal);
}

/// Which formal each argument of @p call is for, by index; empty when they do
/// not fit @p formals: too many, an unknown name, or a formal left out that has
/// no default.  Then the call is unfinished, or calls something else.
std::vector<size_t> match(const Call& call, const std::vector<FormalArgument>& formals) {
    std::vector<size_t> matched;
    std::vector<bool> given(formals.size());
    for (size_t i = 0; i < call.arguments.size(); ++i) {
        const auto& argument = call.arguments[i];
        size_t formal = i;
        if (!argument.name.empty())
            formal = size_t(std::find_if(formals.begin(), formals.end(),
                                         [&](const FormalArgument& f) {
                                             return f.name == argument.name;
                                         }) -
                            formals.begin());
        if (formal >= formals.size())
            return {};
        given[formal] = argument.value || !argument.name.empty();
        matched.push_back(formal);
    }
    for (size_t i = 0; i < formals.size(); ++i)
        if (!given[i] && !formals[i].has_default)
            return {};
    return matched;
}

std::string label_for(const std::string& formal) {
    if (formal.size() <= kMaxNameLength)
        return formal + ":";
    return formal.substr(0, kMaxNameLength - 1) + "…:";
}

} // namespace

void append_argument_hints(const Analyzer& analyzer, const DocumentState& state, int first_line,
                           int last_line, std::vector<lsInlayHint>& hints) {
    const auto buffers = state.tree->getSourceBufferIds();
    if (buffers.empty())
        return;
    const auto& sm = state.tree->sourceManager();
    CallCollector collector(sm, buffers[0], first_line, last_line,
                            !get_structural_index(state).classes.empty());
    state.tree->root().visit(collector);
    auto& calls = collector.calls;
    if (calls.empty())
        return;

    // A macro that uses an argument twice has its calls twice.
    std::stable_sort(calls.begin(), calls.end(),
                     [](const Call& a, const Call& b) { return a.callee < b.callee; });
    calls.erase(std::unique(calls.begin(), calls.end(),
                            [](const Call& a, const Call& b) { return a.callee == b.callee; }),
                calls.end());

    std::vector<Position> callees;
    callees.reserve(calls.size());
    for (const auto& call : calls)
        callees.push_back(call.callee);
    const auto formals = analyzer.callee_formals(state, callees);

    for (size_t c = 0; c < calls.size(); ++c) {
        if (!formals[c])
            continue;
        const auto& arguments = calls[c].arguments;
        const auto matched = match(calls[c], *formals[c]);
        for (size_t i = 0; i < matched.size(); ++i) {
            const auto& argument = arguments[i];
            const auto& formal = (*formals[c])[matched[i]].name;
            if (!argument.value || argument.at.first < first_line ||
                argument.at.first > last_line || speaks_for_itself(*argument.value, formal))
                continue;
            lsInlayHint hint;
            hint.position = lsPosition(argument.at.first, argument.at.second);
            hint.label = label_for(formal);
            hint.kind = optional<lsInlayHintKind>(lsInlayHintKind::Parameter);
            hint.paddingLeft = optional<bool>(false);
            hint.paddingRight = optional<bool>(true);
            hints.push_back(std::move(hint));
        }
    }
}
