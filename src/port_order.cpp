#include "port_order.hpp"

#include <slang/diagnostics/Diagnostics.h>
#include <slang/parsing/Token.h>
#include <slang/parsing/TokenKind.h>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceManager.h>

#include <algorithm>
#include <cctype>
#include <unordered_set>
#include <utility>

using namespace slang;
using namespace slang::syntax;
using slang::parsing::Token;
using slang::parsing::TokenKind;
using slang::parsing::TriviaKind;

namespace {

/// The tokens an `ifdef family directive skipped, or null for another directive.
const TokenList* disabled_tokens(const SyntaxNode& directive) {
    if (const auto* conditional = directive.as_if<ConditionalBranchDirectiveSyntax>())
        return &conditional->disabledTokens;
    if (const auto* unconditional = directive.as_if<UnconditionalBranchDirectiveSyntax>())
        return &unconditional->disabledTokens;
    return nullptr;
}

template <typename Fn> void for_each_directive(const Token& token, Fn&& fn) {
    if (!token)
        return;
    const auto trivia = token.trivia();
    for (const auto& piece : trivia)
        if (piece.kind == TriviaKind::Directive && piece.syntax())
            fn(*piece.syntax());
}

/// What a header's port list says.
struct HeaderPorts {
    std::vector<PortSlot> slots;
    std::unordered_set<std::string_view> internal; // names the body declares
    std::vector<Token> marks; // the names and separators, which make the order

    void add_internal(const PortExpressionSyntax* expr) {
        const auto add = [&](const PortReferenceSyntax& reference) {
            internal.insert(reference.name.valueText());
            marks.push_back(reference.name);
        };
        if (!expr)
            return;
        if (const auto* reference = expr->as_if<PortReferenceSyntax>()) {
            add(*reference);
        } else if (const auto* concat = expr->as_if<PortConcatenationSyntax>()) {
            for (const auto* reference : concat->references)
                add(*reference);
        }
    }

    template <typename Ports> void add_separators(const Ports& ports) {
        for (size_t i = 0; i < ports.getChildCount(); ++i)
            if (const auto child = ports.getChild(i); child.isToken())
                marks.push_back(child.token());
    }

    void read(const AnsiPortListSyntax& list) {
        marks.insert(marks.end(), {list.openParen, list.closeParen});
        add_separators(list.ports);
        // A port without a direction takes the one before it.
        auto direction = TokenKind::InOutKeyword;
        const auto note = [&](const Token& token) {
            if (token)
                direction = token.kind;
        };
        for (const auto* port : list.ports) {
            Token name;
            bool has_default = false;
            if (const auto* implicit = port->as_if<ImplicitAnsiPortSyntax>()) {
                if (const auto* variable = implicit->header->as_if<VariablePortHeaderSyntax>())
                    note(variable->direction);
                else if (const auto* net = implicit->header->as_if<NetPortHeaderSyntax>())
                    note(net->direction);
                name = implicit->declarator->name;
                // An output's is its initial value, not what a blank connects.
                has_default = implicit->declarator->initializer &&
                              direction == TokenKind::InputKeyword;
            } else {
                const auto& explicit_port = port->as<ExplicitAnsiPortSyntax>();
                note(explicit_port.direction);
                name = explicit_port.name;
            }
            slots.push_back({std::string(name.rawText()), has_default});
            internal.insert(name.valueText());
            marks.push_back(name);
        }
    }

    void read(const NonAnsiPortListSyntax& list) {
        marks.insert(marks.end(), {list.openParen, list.closeParen});
        add_separators(list.ports);
        for (const auto* port : list.ports) {
            PortSlot slot; // no name: `a[3:0]`, `{a, b}` and an empty entry
            if (const auto* explicit_port = port->as_if<ExplicitNonAnsiPortSyntax>()) {
                slot.name = explicit_port->name.rawText();
                marks.push_back(explicit_port->name);
                add_internal(explicit_port->expr);
            } else if (const auto* implicit = port->as_if<ImplicitNonAnsiPortSyntax>()) {
                const auto* reference = implicit->expr->as_if<PortReferenceSyntax>();
                if (reference && !reference->select)
                    slot.name = reference->name.rawText();
                add_internal(implicit->expr);
            }
            slots.push_back(std::move(slot));
        }
    }
};

/// Whether @p a and @p b are one place of one file, which an `include read
/// twice has two buffers for.
bool same_place(const SourceManager& sm, SourceLocation a, SourceLocation b) {
    a = sm.getFullyExpandedLoc(a);
    b = sm.getFullyExpandedLoc(b);
    return a.offset() == b.offset() &&
           sm.getSourceText(a.buffer()).data() == sm.getSourceText(b.buffer()).data();
}

} // namespace

std::optional<size_t> offset_in_buffer(const SourceManager& sm, SourceLocation location,
                                       BufferID buffer) {
    while (location.valid()) {
        if (location.buffer() != buffer)
            location = sm.getFullyExpandedLoc(location);
        if (location.buffer() == buffer)
            return location.offset();
        location = sm.getIncludedFrom(location.buffer());
    }
    return std::nullopt;
}

bool follows_conditional_directive(const Token& token) {
    bool found = false;
    for_each_directive(token, [&](const SyntaxNode& directive) {
        found = found || disabled_tokens(directive) != nullptr;
    });
    return found;
}

std::vector<SourceLocation> skipped_branches(const Token& token) {
    std::vector<SourceLocation> out;
    for_each_directive(token, [&](const SyntaxNode& directive) {
        if (const auto* tokens = disabled_tokens(directive); tokens && !tokens->empty())
            out.push_back(directive.getFirstToken().location());
    });
    return out;
}

bool skips_port_declaration(const Token& token) {
    bool found = false;
    for_each_directive(token, [&](const SyntaxNode& directive) {
        const auto* tokens = disabled_tokens(directive);
        if (!tokens)
            return;
        // A direction also stands in parentheses, and in the body of a subroutine
        // or clocking block.
        int parentheses = 0;
        bool inside = false, prototype = false;
        for (const auto& skipped : *tokens) {
            switch (skipped.kind) {
                case TokenKind::OpenParenthesis:
                    ++parentheses;
                    break;
                case TokenKind::CloseParenthesis:
                    --parentheses;
                    break;
                case TokenKind::ImportKeyword:
                case TokenKind::ExportKeyword:
                case TokenKind::ExternKeyword:
                    prototype = true;
                    break;
                case TokenKind::Semicolon:
                    prototype = false;
                    break;
                case TokenKind::FunctionKeyword:
                case TokenKind::TaskKeyword:
                case TokenKind::ClockingKeyword:
                    inside = !prototype;
                    break;
                case TokenKind::EndFunctionKeyword:
                case TokenKind::EndTaskKeyword:
                case TokenKind::EndClockingKeyword:
                    inside = false;
                    break;
                case TokenKind::InputKeyword:
                case TokenKind::OutputKeyword:
                case TokenKind::InOutKeyword:
                case TokenKind::RefKeyword:
                    found = found || (parentheses <= 0 && !inside);
                    break;
                default:
                    break;
            }
        }
    });
    return found;
}

bool module_name_is_conditional(const HierarchyInstantiationSyntax& statement, const Token& end) {
    int depth = 0; // of the chains opened after the name
    bool after_name = false;
    bool covered = false;
    for (auto it = statement.tokens_begin(); it != statement.tokens_end(); ++it) {
        const Token token = *it;
        if (after_name) {
            for_each_directive(token, [&](const SyntaxNode& directive) {
                const auto* skipped = disabled_tokens(directive);
                if (!skipped)
                    return;
                if (directive.kind == SyntaxKind::IfDefDirective ||
                    directive.kind == SyntaxKind::IfNDefDirective)
                    ++depth;
                else if (depth == 0)
                    covered = true;
                else if (directive.kind == SyntaxKind::EndIfDirective)
                    --depth;
                // A branch that ends the statement starts another one.
                for (const auto& other : *skipped)
                    covered = covered || other.kind == TokenKind::Semicolon;
            });
        }
        if (token.location() == end.location())
            break;
        after_name = after_name || token.location() == statement.type.location();
    }
    return covered;
}

bool has_synthesis_pragma(std::string_view text) {
    const auto same_letter = [](unsigned char a, unsigned char b) { return std::tolower(a) == b; };
    for (const std::string_view word :
         {"translate_off", "translate_on", "synthesis_off", "synthesis_on", "rtl_synthesis"})
        if (std::search(text.begin(), text.end(), word.begin(), word.end(), same_letter) !=
            text.end())
            return true;
    return false;
}

std::vector<SourceLocation> parse_error_locations(const SyntaxTree& tree) {
    std::vector<SourceLocation> out;
    // slang has no const accessor; this only reads.
    for (const auto& diagnostic : const_cast<SyntaxTree&>(tree).diagnostics())
        if (diagnostic.isError())
            out.push_back(tree.sourceManager().getFullyExpandedLoc(diagnostic.location));
    return out;
}

PortOrderReader::PortOrderReader(const SyntaxTree& tree)
    : sm_(tree.sourceManager()), errors_(parse_error_locations(tree)) {
    if (const auto* unit = tree.root().as_if<CompilationUnitSyntax>()) {
        for (const auto* member : unit->members)
            note_disabled_modules(*member);
        note_disabled_modules(unit->endOfFile);
    } else if (const auto* member = tree.root().as_if<MemberSyntax>()) {
        // A file of one member has that as its root, and its end only here.
        note_disabled_modules(*member);
        note_disabled_modules(tree.getMetadata().eofToken);
    }
    // A guarded file included twice is skipped the second time: the module in
    // there is the one that was taken.
    std::erase_if(skipped_modules_, [&](const ModuleNameSite& skipped) {
        return std::any_of(taken_modules_.begin(), taken_modules_.end(), [&](const auto& taken) {
            return taken.name == skipped.name && same_place(sm_, taken.location, skipped.location);
        });
    });
}

void PortOrderReader::note_disabled_modules(const MemberSyntax& member) {
    // A skipped branch is trivia of the token after it: the first one of a
    // member, or the one that ends the scope.  A body's first token also has
    // the branches that hold headers only.
    note_disabled_modules(member.getFirstToken());
    if (const auto* module = member.as_if<ModuleDeclarationSyntax>()) {
        const auto& name = module->header->name;
        taken_modules_.push_back({name.valueText(), name.location()});
        for (const auto* inner : module->members)
            note_disabled_modules(*inner);
        note_disabled_modules(module->endmodule);
    }
}

void PortOrderReader::note_disabled_modules(const Token& token) {
    for_each_directive(token, [&](const SyntaxNode& directive) {
        const auto* tokens = disabled_tokens(directive);
        if (!tokens)
            return;
        bool after_keyword = false;
        bool after_virtual = false; // `virtual interface bus_if vif;`
        for (const auto& skipped : *tokens) {
            if (std::exchange(after_virtual, skipped.kind == TokenKind::VirtualKeyword))
                continue;
            switch (skipped.kind) {
                case TokenKind::ModuleKeyword:
                case TokenKind::MacromoduleKeyword:
                case TokenKind::InterfaceKeyword:
                case TokenKind::ProgramKeyword:
                    after_keyword = true;
                    continue;
                case TokenKind::AutomaticKeyword:
                case TokenKind::StaticKeyword:
                    continue;
                case TokenKind::Identifier:
                    if (after_keyword)
                        skipped_modules_.push_back({skipped.valueText(), skipped.location()});
                    break;
                default:
                    break;
            }
            after_keyword = false;
        }
    });
}

PortOrder PortOrderReader::read(const ModuleDeclarationSyntax& module) const {
    const auto& header = *module.header;
    PortOrder order;
    const auto fail = [&](PortOrderStatus status) {
        order.status = status;
        order.slots.clear();
        return order;
    };

    bool conditional = false;
    bool included = false;
    bool pragma = false;
    bool empty_macro = false;
    const auto look = [&](const Token& token) {
        conditional = conditional || follows_conditional_directive(token);
        for_each_directive(token, [&](const SyntaxNode& directive) {
            included = included || directive.kind == SyntaxKind::IncludeDirective;
            // A usage is trivia of the token after it, its own first one
            // unless it writes none.
            empty_macro = empty_macro ||
                          (directive.kind == SyntaxKind::MacroUsage &&
                           sm_.getFullyExpandedLoc(token.location()) !=
                               sm_.getFullyExpandedLoc(directive.getFirstToken().location()));
        });
        for (const auto& piece : token.trivia())
            pragma = pragma || ((piece.kind == TriviaKind::LineComment ||
                                 piece.kind == TriviaKind::BlockComment) &&
                                has_synthesis_pragma(piece.getRawText()));
    };
    look(header.semi);
    if (header.ports)
        for (auto it = header.ports->tokens_begin(); it != header.ports->tokens_end(); ++it)
            look(*it);
    if (conditional)
        return fail(PortOrderStatus::ConditionalPorts);
    // The parse may have been served the header's directives alone, and says
    // nothing about the ports that leaves out.
    if (included)
        return fail(PortOrderStatus::IncludedPorts);
    if (pragma)
        return fail(PortOrderStatus::PragmaPorts);

    // From the end of the name or parameter list to the `;`: an unknown macro
    // there is an error and leaves its ports out of the tree.
    const Token before = header.parameters ? header.parameters->getLastToken() : header.name;
    const auto buffer = sm_.getFullyExpandedLoc(before.location()).buffer();
    const auto begin = offset_in_buffer(sm_, before.location(), buffer);
    const auto end = offset_in_buffer(sm_, header.semi.location(), buffer);
    if (header.semi.isMissing() || !begin || !end)
        return fail(PortOrderStatus::Broken);
    for (const auto error : errors_) {
        const auto at = offset_in_buffer(sm_, error, buffer);
        if (at && *begin <= *at && *at <= *end)
            return fail(PortOrderStatus::Broken);
    }

    HeaderPorts ports;
    if (header.ports) {
        if (const auto* ansi = header.ports->as_if<AnsiPortListSyntax>())
            ports.read(*ansi);
        else if (const auto* non_ansi = header.ports->as_if<NonAnsiPortListSyntax>())
            ports.read(*non_ansi);
        else
            return fail(PortOrderStatus::NotListed); // `(.*)`
    }
    // Another build may define the macro with other ports.  A macro for a type,
    // a width or a direction leaves the order alone.
    if (empty_macro || std::any_of(ports.marks.begin(), ports.marks.end(), [&](const Token& mark) {
            return mark && sm_.isMacroLoc(mark.location());
        }))
        return fail(PortOrderStatus::MacroPorts);

    // `module m(); input a;`: `a` is a port the header gives no place to.
    for (const auto* member : module.members) {
        const auto* declaration = member->as_if<PortDeclarationSyntax>();
        if (!declaration)
            continue;
        for (const auto* declarator : declaration->declarators)
            if (!ports.internal.contains(declarator->name.valueText()))
                return fail(PortOrderStatus::NotListed);
    }

    std::unordered_set<std::string_view> seen;
    for (const auto& slot : ports.slots)
        if (!slot.name.empty() && !seen.insert(bare_port_name(slot.name)).second)
            return fail(PortOrderStatus::Duplicate);

    order.status = PortOrderStatus::Known;
    order.slots = std::move(ports.slots);
    return order;
}
