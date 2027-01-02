// The formatter decides what a token is from the tokens around it; slang's
// parser decides from the grammar.  For every corpus file slang parses
// cleanly, this checks the facts SyntaxPass and WrapPass derive against the
// syntax node that owns the same source token.  The formatter keeps its own
// heuristics at run time -- it must format code that does not parse -- and
// this test is what keeps those heuristics honest on code that does.
// (docs/dev/formatter-contracts.md)
#include <catch2/catch_test_macros.hpp>

#include "config.hpp"
#include "features/formatter_lexer.hpp"
#include "features/formatter_branches.hpp"
#include "formatter_corpus.hpp"
#include "formatter_corpus_tree.hpp"

#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceManager.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace {

using slang::parsing::TokenKind;
using slang::syntax::SyntaxKind;
using slang::syntax::SyntaxNode;

// The syntax node a source token belongs to, and that node's own parent.
// slang v12 flattens lists into their owner, so no list node sits between.
struct Owner {
    TokenKind kind;
    SyntaxKind owner;
    SyntaxKind grandparent;
    // The owner is the replicated concatenation of a `{n{...}}`, not its
    // multiplier: in `{{N}{a}}` both braces are concatenations under it.
    bool replicated = false;
    // An initializer's `=`: its declarator is an enum's member.
    bool enum_member = false;
    // The declarator the token belongs to -- its name, or its initializer's
    // `=` -- declares a variable, a net, a member or a port in a body
    // (declares_variables()).
    bool of_variable = false;
    // The parameter override the token belongs to is an instance's, not a
    // class specialization's.
    bool of_instance = false;
    // The declaration the token belongs to declares variables
    // (declares_variables()).
    bool declares = false;
};

// Does `node` declare variables var_declaration lines up -- a variable, net,
// member or genvar declaration whose type is not a struct, union or enum
// written out in it -- or a port?
bool declares_variables(const SyntaxNode& node) {
    const slang::syntax::DataTypeSyntax* type = nullptr;
    switch (node.kind) {
    case SyntaxKind::DataDeclaration: type = node.as<slang::syntax::DataDeclarationSyntax>().type; break;
    case SyntaxKind::NetDeclaration: type = node.as<slang::syntax::NetDeclarationSyntax>().type; break;
    case SyntaxKind::StructUnionMember: type = node.as<slang::syntax::StructUnionMemberSyntax>().type; break;
    case SyntaxKind::LocalVariableDeclaration:
        type = node.as<slang::syntax::LocalVariableDeclarationSyntax>().type;
        break;
    case SyntaxKind::GenvarDeclaration:
    case SyntaxKind::PortDeclaration:
    case SyntaxKind::ImplicitAnsiPort: return true;
    default: return false;
    }
    return type->kind != SyntaxKind::StructType && type->kind != SyntaxKind::UnionType &&
           type->kind != SyntaxKind::EnumType;
}

void collect(const SyntaxNode& node, const slang::SourceManager& sm, slang::BufferID buffer,
             std::map<size_t, Owner>& out) {
    const SyntaxNode* owner = &node;
    for (size_t i = 0; i < node.getChildCount(); ++i) {
        if (const SyntaxNode* child = node.childNode(i)) {
            collect(*child, sm, buffer, out);
            continue;
        }
        const slang::parsing::Token tok = node.childToken(i);
        if (!tok || tok.isMissing() || !owner)
            continue;
        const slang::SourceLocation loc = tok.location();
        if (sm.isMacroLoc(loc) || !sm.isFileLoc(loc) || loc.buffer() != buffer)
            continue;
        const SyntaxNode* gp = owner->parent;
        const bool replicated =
            gp && gp->kind == SyntaxKind::MultipleConcatenationExpression &&
            gp->as<slang::syntax::MultipleConcatenationExpressionSyntax>().concatenation.get() == owner;
        const bool enum_member = gp && gp->kind == SyntaxKind::Declarator && gp->parent &&
                                 gp->parent->kind == SyntaxKind::EnumType;
        // A genvar's name has no declarator around it.
        const SyntaxNode* declaration = owner->kind == SyntaxKind::EqualsValueClause && gp ? gp->parent : gp;
        const bool of_variable = declaration && declares_variables(*declaration) &&
                                 (owner->kind == SyntaxKind::Declarator || owner->kind == SyntaxKind::IdentifierName ||
                                  gp->kind == SyntaxKind::Declarator);
        const bool of_instance = gp && gp->kind == SyntaxKind::ParameterValueAssignment && gp->parent &&
                                 gp->parent->kind == SyntaxKind::HierarchyInstantiation;
        out[loc.offset()] = {tok.kind,   owner->kind, gp ? gp->kind : SyntaxKind::Unknown,
                             replicated, enum_member, of_variable, of_instance, declares_variables(*owner)};
    }
}

struct Fact {
    const char* name;
    // What the formatter decided for the token.
    std::function<bool(const svfmt::Tok&)> formatter;
    // What the grammar says.
    std::function<bool(const Owner&)> grammar;
    // The formatter's fact is wider than the grammar's node on purpose
    // (`starts_argument_list` is any call-shaped `(`, instances and gate
    // terminals included); only a grammar `yes` it missed is a mismatch.
    bool one_way = false;
};

bool is_unit_keyword(TokenKind k) {
    return k == TokenKind::ModuleKeyword || k == TokenKind::MacromoduleKeyword || k == TokenKind::InterfaceKeyword ||
           k == TokenKind::ProgramKeyword || k == TokenKind::PackageKeyword;
}

bool is_subroutine_keyword(TokenKind k) { return k == TokenKind::FunctionKeyword || k == TokenKind::TaskKeyword; }

const std::vector<Fact>& facts() {
    static const std::vector<Fact> table = {
        // Every unit with an end keyword of its own, classes and checkers
        // included.
        {"opens_design_unit",
         [](const svfmt::Tok& t) { return t.immutable.syntax.role == svfmt::TokenRole::DesignUnitOpen; },
         [](const Owner& o) {
             switch (o.kind) {
             case TokenKind::ClassKeyword: return o.owner == SyntaxKind::ClassDeclaration;
             case TokenKind::CheckerKeyword: return o.owner == SyntaxKind::CheckerDeclaration;
             case TokenKind::PrimitiveKeyword: return o.owner == SyntaxKind::UdpDeclaration;
             case TokenKind::ConfigKeyword: return o.owner == SyntaxKind::ConfigDeclaration;
             default:
                 return is_unit_keyword(o.kind) &&
                        (o.owner == SyntaxKind::ModuleHeader || o.owner == SyntaxKind::ProgramHeader ||
                         o.owner == SyntaxKind::PackageHeader || o.owner == SyntaxKind::InterfaceHeader);
             }
         }},
        // A `function`/`task` with no body: extern, DPI, pure virtual, a
        // modport's import.  A `typedef class c;` forward declaration too.
        {"is_prototype",
         [](const svfmt::Tok& t) { return t.immutable.syntax.role == svfmt::TokenRole::Prototype; },
         [](const Owner& o) {
             // slang puts the `class` of `typedef class c;` in a
             // ForwardTypeRestriction under the declaration.
             if (o.kind == TokenKind::ClassKeyword)
                 return o.owner == SyntaxKind::ForwardTypedefDeclaration ||
                        (o.owner == SyntaxKind::ForwardTypeRestriction &&
                         o.grandparent == SyntaxKind::ForwardTypedefDeclaration);
             if (!is_subroutine_keyword(o.kind))
                 return false;
             return o.owner == SyntaxKind::DPIExport ||
                    (o.owner == SyntaxKind::FunctionPrototype && o.grandparent != SyntaxKind::FunctionDeclaration &&
                     o.grandparent != SyntaxKind::TaskDeclaration);
         }},
        // A unit header's ports; a modport's list is laid out as a modport.
        {"starts_port_list",
         [](const svfmt::Tok& t) {
             return t.lex.kind == TokenKind::OpenParenthesis && t.immutable.syntax.bracket == svfmt::BracketKind::PortList;
         },
         [](const Owner& o) {
             return o.kind == TokenKind::OpenParenthesis && o.grandparent != SyntaxKind::ModportItem &&
                    (o.owner == SyntaxKind::AnsiPortList || o.owner == SyntaxKind::NonAnsiPortList);
         }},
        {"is_case_item_colon",
         [](const svfmt::Tok& t) { return t.immutable.syntax.role == svfmt::TokenRole::CaseItemColon; },
         [](const Owner& o) {
             return o.kind == TokenKind::Colon &&
                    (o.owner == SyntaxKind::StandardCaseItem || o.owner == SyntaxKind::DefaultCaseItem ||
                     o.owner == SyntaxKind::PatternCaseItem || o.owner == SyntaxKind::RandCaseItem);
         }},
        // The inner `{` of `{4{a}}` and of `'{2{x}}`.
        {"is_replication_brace",
         [](const svfmt::Tok& t) {
             return t.lex.kind == TokenKind::OpenBrace && t.immutable.syntax.bracket == svfmt::BracketKind::Replication;
         },
         [](const Owner& o) {
             return o.kind == TokenKind::OpenBrace &&
                    (o.replicated || o.owner == SyntaxKind::ReplicatedAssignmentPattern);
         }},
        {"enum body",
         [](const svfmt::Tok& t) {
             return t.lex.kind == TokenKind::OpenBrace && t.mutable_.wrap.list_kind == svfmt::WrapListKind::EnumBody;
         },
         [](const Owner& o) { return o.kind == TokenKind::OpenBrace && o.owner == SyntaxKind::EnumType; }},
        {"is_block_name_colon",
         [](const svfmt::Tok& t) { return t.immutable.syntax.role == svfmt::TokenRole::BlockNameColon; },
         [](const Owner& o) { return o.kind == TokenKind::Colon && o.owner == SyntaxKind::NamedBlockClause; }},
        {"is_pattern_key_colon",
         [](const svfmt::Tok& t) { return t.immutable.syntax.role == svfmt::TokenRole::PatternKeyColon; },
         [](const Owner& o) {
             return o.kind == TokenKind::Colon && (o.owner == SyntaxKind::AssignmentPatternItem ||
                                                   o.owner == SyntaxKind::NamedStructurePatternMember);
         }},
        {"starts_argument_list",
         [](const svfmt::Tok& t) {
             const svfmt::BracketKind k = t.immutable.syntax.bracket;
             return t.lex.kind == TokenKind::OpenParenthesis &&
                    (k == svfmt::BracketKind::ArgList || k == svfmt::BracketKind::PortList ||
                     k == svfmt::BracketKind::SubroutineFormals);
         },
         [](const Owner& o) { return o.kind == TokenKind::OpenParenthesis && o.owner == SyntaxKind::ArgumentList; },
         true},
        // An instance's `#(` is an InstanceParams; a delay's `#(` is a Grouping
        // (laid out as a `#(...)` list all the same, opens_delay()).
        {"starts_parameter_list",
         [](const svfmt::Tok& t) {
             return t.lex.kind == TokenKind::OpenParenthesis && svfmt::is_parameter_list(t.immutable.syntax.bracket);
         },
         [](const Owner& o) {
             return o.kind == TokenKind::OpenParenthesis &&
                    (o.owner == SyntaxKind::ParameterPortList || o.owner == SyntaxKind::ParameterValueAssignment);
         },
         true},
        {"enum value assign",
         [](const svfmt::Tok& t) { return t.immutable.syntax.role == svfmt::TokenRole::EnumValueAssign; },
         [](const Owner& o) {
             return o.kind == TokenKind::Equals && o.owner == SyntaxKind::EqualsValueClause && o.enum_member;
         }},
        // An element's direction, or the `import`/`export`/`clocking` in its
        // place.
        {"modport direction",
         [](const svfmt::Tok& t) { return t.immutable.syntax.role == svfmt::TokenRole::ModportDirection; },
         [](const Owner& o) {
             return (o.owner == SyntaxKind::ModportSimplePortList || o.owner == SyntaxKind::ModportSubroutinePortList ||
                     o.owner == SyntaxKind::ModportClockingPort) &&
                    o.kind != TokenKind::Comma && o.kind != TokenKind::Identifier;
         }},
        // A variable, net, member or port declaration's names and
        // initializers -- not a formal's, a parameter's, a typedef's or a
        // `for` header's.
        {"declarator name",
         [](const svfmt::Tok& t) { return t.immutable.syntax.role == svfmt::TokenRole::DeclaratorName; },
         [](const Owner& o) { return o.kind == TokenKind::Identifier && o.of_variable; }},
        {"initializer assign",
         [](const svfmt::Tok& t) { return t.immutable.syntax.role == svfmt::TokenRole::InitializerAssign; },
         [](const Owner& o) { return o.kind == TokenKind::Equals && o.of_variable; }},
        {"declaration end",
         [](const svfmt::Tok& t) { return t.immutable.syntax.role == svfmt::TokenRole::DeclarationEnd; },
         [](const Owner& o) { return o.kind == TokenKind::Semicolon && o.declares; }},
        // A header's port's or a body's; a subroutine formal and a clocking
        // signal have no port header.
        {"port direction",
         [](const svfmt::Tok& t) { return t.immutable.syntax.role == svfmt::TokenRole::PortDirection; },
         [](const Owner& o) {
             return svfmt::is_port_direction(o.kind) &&
                    (o.owner == SyntaxKind::VariablePortHeader || o.owner == SyntaxKind::NetPortHeader ||
                     o.owner == SyntaxKind::InterfacePortHeader || o.owner == SyntaxKind::ExplicitAnsiPort);
         }},
        {"connection open",
         [](const svfmt::Tok& t) { return t.immutable.syntax.role == svfmt::TokenRole::ConnectionOpen; },
         [](const Owner& o) {
             return o.kind == TokenKind::OpenParenthesis &&
                    (o.owner == SyntaxKind::NamedPortConnection ||
                     (o.owner == SyntaxKind::NamedParamAssignment && o.of_instance));
         }},
    };
    return table;
}

struct FactCheck {
    std::vector<std::string> mismatches;
    int files = 0, external = 0;

    void file(const lvtest::CorpusFile& f) {
        // With its own directory and lazyverilog.f's include dirs and
        // defines, as a project compiles it: a file that includes a header
        // parses too.
        const lvtest::CorpusTree parsed = lvtest::parse_corpus_file(f);
        if (!parsed.clean)
            return;
        const auto& tree = parsed.tree;
        ++files;
        external += f.external;
        std::map<size_t, Owner> owners;
        collect(tree->root(), tree->sourceManager(), parsed.buffer, owners);

        FormatOptions opts;
        svfmt::TokenStream tokens = svfmt::TokenCollector(f.text, opts).collect();
        svfmt::format_tokens(tokens, opts);
        for (const svfmt::Tok& t : tokens) {
            if (!svfmt::is_code_token(t) || !t.lex.range.start().valid())
                continue;
            const auto it = owners.find(t.lex.range.start().offset());
            // Inactive `ifdef branches and macro bodies have no syntax node.
            if (it == owners.end() || it->second.kind != t.lex.kind)
                continue;
            for (const Fact& fact : facts()) {
                const bool ours = fact.formatter(t), theirs = fact.grammar(it->second);
                if (ours == theirs || (fact.one_way && ours) || mismatches.size() >= 60)
                    continue;
                const size_t off = t.lex.range.start().offset();
                const size_t bol = f.text.rfind('\n', off == 0 ? 0 : off - 1);
                const size_t eol = f.text.find('\n', off);
                const std::string line = f.text.substr(bol == std::string::npos ? 0 : bol + 1,
                                                       (eol == std::string::npos ? f.text.size() : eol) -
                                                           (bol == std::string::npos ? 0 : bol + 1));
                mismatches.push_back(std::string(fact.name) + (ours ? " set, grammar says no" : " missing") +
                                     ": `" + t.lex.text + "` in " + f.name + " (" +
                                     std::string(slang::syntax::toString(it->second.owner)) + "): " + line);
            }
        }
    }
    std::string report() const {
        std::string text;
        for (const auto& m : mismatches)
            text += m + "\n";
        return text;
    }
};

} // namespace

TEST_CASE("formatter facts agree with the slang syntax tree", "[formatter][cst-oracle]") {
    FactCheck check;
    for (const lvtest::CorpusFile& f : lvtest::corpus())
        check.file(f);
    INFO("files checked: " << check.files);
    INFO(check.report());
    // Nearly every repo file parses with its include dirs and defines; the
    // few that do not are fragments.  Far fewer means the inputs broke.
    CHECK(check.files - check.external >= 80);
    // Many external files use a macro or header from another directory and
    // do not parse with their own; ibex, cva6 and cv32e40p leave about 830
    // that do.  Far fewer means the corpus did not load.
    if (lvtest::external_corpus())
        CHECK(check.external >= 100);
    CHECK(check.mismatches.empty());
}

// Constructs the repo's corpus does not hold.
TEST_CASE("formatter facts agree with the slang syntax tree: rare constructs", "[formatter][cst-oracle]") {
    const std::pair<const char*, const char*> inputs[] = {
        {"a qualified declaration with a body",
         "module m;\nenum {A, B} a;\nstatic enum {C, D} b = C;\nstatic struct packed { logic x, y; } c;\n"
         "initial begin\nautomatic enum {E, F} d;\nautomatic int e = 1;\nend\nendmodule\n"
         "class c;\nrand enum {A, B} a;\nprotected enum bit [1:0] {C, D} b, d;\nlocal rand int e;\nendclass\n"},
        {"header ports",
         "module m import p::*; #(int W = 1, N = W) (\ninput a, b [2] = '{0, 1}, c = {a, b},\n"
         "(* k = {1, 2} *) output var logic [W-1:0] d,\nbus_if.master e [2], interface.slave f, interface g,\n"
         "input p::t #(1, 2) h, i = '{default: 0},\ninput .j(a[1]), output .k({b, c}),\n"
         "input struct packed { logic x; } l, m1);\nendmodule\n"},
        {"header ports around a directive",
         "`define WIDE\nmodule m (\noutput p::cfg_t\n`ifdef WIDE\n[7:0]\n`endif\ncfg,\n"
         "input logic\n`ifndef WIDE\n[7:0]\n`endif\na,\ninput p::t #(W[1]) b\n);\nendmodule\n"},
        {"a default without a type", "module m (a = '{1, 2}, b, output c);\nendmodule\n"},
        {"non-ANSI headers",
         "module m (a, b);\ninput a, b;\nendmodule\nmodule n (.p(q), r);\ninput q, r;\nendmodule\n"
         "module o ({a, b}, bb);\ninput a, b, bb;\nendmodule\nmodule p (a[1:0], b);\ninput [1:0] a, b;\nendmodule\n"},
    };
    for (const auto& [name, src] : inputs) {
        FactCheck check;
        check.file({name, src});
        INFO(name << ": " << check.report());
        CHECK(check.files == 1); // slang reads it without an error
        CHECK(check.mismatches.empty());
    }
}

TEST_CASE("enclosing_open and opens_struct_body match a backward walk", "[formatter][cst-oracle]") {
    // SyntaxPass computes it in one pass from the token before; check that
    // against walking back over closed groups, on every corpus file.
    auto walk = [](const svfmt::TokenStream& tokens, size_t idx) {
        for (size_t n = idx; n > 0; --n) {
            const size_t i = n - 1;
            const TokenKind k = tokens[i].lex.kind;
            if (k == TokenKind::CloseParenthesis || k == TokenKind::CloseBracket || k == TokenKind::CloseBrace) {
                const size_t open = tokens[i].immutable.syntax.matching_token;
                if (open == svfmt::npos || open >= i)
                    return svfmt::npos;
                n = open + 1;
                continue;
            }
            if (k == TokenKind::OpenParenthesis || k == TokenKind::OpenBracket || k == TokenKind::OpenBrace ||
                k == TokenKind::ApostropheOpenBrace)
                return i;
        }
        return svfmt::npos;
    };
    // `struct packed {`: the struct or union keyword is in the brace's
    // header, before any `;`, `{` or `}` -- walking back from the brace.  A
    // macro call's arguments are skipped whole, and a brace inside them looks
    // no further back than the call's `(`.
    auto body_walk = [](const svfmt::TokenStream& tokens, size_t brace) {
        if (tokens[brace].lex.kind != TokenKind::OpenBrace)
            return false;
        auto macro_before = [&](size_t open) {
            for (size_t m = open; m > 0; --m)
                if (svfmt::is_code_token(tokens[m - 1]))
                    return tokens[m - 1].lex.kind == TokenKind::MacroUsage;
            return false;
        };
        for (size_t n = brace; n > 0; --n) {
            const auto& t = tokens[n - 1];
            if (!svfmt::is_code_token(t))
                continue;
            const TokenKind k = t.lex.kind;
            if (k == TokenKind::CloseParenthesis) {
                const size_t open = t.immutable.syntax.matching_token;
                if (open != svfmt::npos && open < n - 1 && macro_before(open)) {
                    n = open + 1;
                    continue;
                }
            }
            if (k == TokenKind::OpenParenthesis && macro_before(n - 1))
                return false;
            if (k == TokenKind::Semicolon || k == TokenKind::OpenBrace || k == TokenKind::CloseBrace)
                return false;
            if (k == TokenKind::StructKeyword || k == TokenKind::UnionKeyword)
                return true;
        }
        return false;
    };
    FormatOptions opts;
    int mismatches = 0, body_mismatches = 0, files = 0;
    for (const lvtest::CorpusFile& f : lvtest::corpus()) {
        svfmt::TokenStream tokens = svfmt::TokenCollector(f.text, opts).collect();
        svfmt::format_tokens(tokens, opts);
        ++files;
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (tokens[i].immutable.syntax.enclosing_open != walk(tokens, i)) {
                if (mismatches++ < 5)
                    UNSCOPED_INFO(f.name << " token " << i << " `" << tokens[i].lex.text << "`");
            }
            const bool struct_body = tokens[i].lex.kind == TokenKind::OpenBrace &&
                                     tokens[i].immutable.syntax.bracket == svfmt::BracketKind::StructBody;
            if (struct_body != body_walk(tokens, i)) {
                if (body_mismatches++ < 5)
                    UNSCOPED_INFO(f.name << " brace " << i << " struct body fact differs");
            }
        }
    }
    CHECK(body_mismatches == 0);
    INFO("files " << files);
    CHECK(files > 10);
    CHECK(mismatches == 0);
}

namespace {

// A slang statement or member that starts at a source token: its kind and
// its parent's.
struct Start {
    SyntaxKind kind;
    SyntaxKind parent;
};

// The first token of `node` that is written: an implicit type (`cp:
// coverpoint x` has one before its label) has none.
slang::parsing::Token first_written_token(const SyntaxNode& node) {
    for (size_t i = 0; i < node.getChildCount(); ++i) {
        if (const SyntaxNode* child = node.childNode(i)) {
            if (const slang::parsing::Token t = first_written_token(*child))
                return t;
            continue;
        }
        const slang::parsing::Token t = node.childToken(i);
        if (t && !t.isMissing() && !t.rawText().empty())
            return t;
    }
    return {};
}

void collect_starts(const SyntaxNode& node, const slang::SourceManager& sm, slang::BufferID buffer,
                    std::map<size_t, std::vector<Start>>& out) {
    if (slang::syntax::StatementSyntax::isKind(node.kind) || slang::syntax::MemberSyntax::isKind(node.kind)) {
        const slang::parsing::Token tok = first_written_token(node);
        const slang::SourceLocation loc = tok ? tok.location() : slang::SourceLocation();
        if (tok && !tok.isMissing() && !sm.isMacroLoc(loc) && sm.isFileLoc(loc) && loc.buffer() == buffer)
            out[loc.offset()].push_back({node.kind, node.parent ? node.parent->kind : SyntaxKind::Unknown});
    }
    for (size_t i = 0; i < node.getChildCount(); ++i)
        if (const SyntaxNode* child = node.childNode(i))
            collect_starts(*child, sm, buffer, out);
}

bool is_block_statement(SyntaxKind k) {
    return k == SyntaxKind::SequentialBlockStatement || k == SyntaxKind::ParallelBlockStatement ||
           k == SyntaxKind::GenerateBlock;
}

// The known differences between `starts_item` and slang's statement and
// member starts: where the item parser's granularity differs from the
// grammar's on purpose (inventory J, plus those named here).  Returns the
// class, or "" for a real disagreement.  Of inventory J's list, a prefix
// label or attribute starts its item as slang's statement does, a `for`
// header's declaration and a DPI import's prototype are no start slang
// reports, a generate region's items are members both ways, and macro items
// and directive and comment lines are no slang tokens: none needs a class.
std::string start_difference(const svfmt::TokenStream& tokens, size_t i, const std::vector<Start>* slang_starts,
                             const Owner& owner) {
    const svfmt::Tok& t = tokens[i];
    const auto& s = t.immutable.syntax;
    const TokenKind k = t.lex.kind;
    if (s.starts_item) {
        // Ours, not slang's.
        if (s.item_kind == svfmt::ItemKind::BlockFooter)
            return "BlockFooter";  // end*, join*, endcase, `}`: no statement of their own
        if (k == TokenKind::ElseKeyword)
            return "else";  // an else clause is no statement
        if (k == TokenKind::WhileKeyword && owner.owner == SyntaxKind::DoWhileStatement)
            return "do-while while";  // part of the do statement
        if (s.item_kind == svfmt::ItemKind::CaseItem)
            return "case item";  // a case item's labels are no statement; its body is
        // `constraint c { a < b; }`, `randomize() with { a < b; }`: a
        // constraint item is neither statement nor member.
        const size_t open = s.enclosing_open;
        if (open < tokens.size() && (tokens[open].immutable.syntax.bracket == svfmt::BracketKind::ConstraintBrace ||
                                     tokens[open].immutable.syntax.bracket == svfmt::BracketKind::BraceBlock))
            return "constraint block item";
        // `property p; @(posedge c) a |-> b; endproperty`: a property's or
        // sequence's body is an expression.  The merged stream has no
        // item_parent; there the body is a start inside a property.
        const size_t parent = s.item_parent;
        if (parent < tokens.size() ? tokens[parent].lex.kind == TokenKind::PropertyKeyword ||
                                         tokens[parent].lex.kind == TokenKind::SequenceKeyword
                                   : s.in_property_expr)
            return "property/sequence body";
        return "";
    }
    // Slang's, not ours.
    for (const Start& st : *slang_starts) {
        // `if (c) begin`, `always_ff @(e) begin`, `A: begin`: the block
        // opener joins the header it follows.
        if (is_block_statement(st.kind) &&
            (s.item_kind == svfmt::ItemKind::BlockHeader || s.item_kind == svfmt::ItemKind::CaseItem))
            return "block opener in its header";
        // `@(e) x = 1;`, `always @(e)`, `wait (c) x = 1;`: one item.
        if (st.kind == SyntaxKind::TimingControlStatement || st.kind == SyntaxKind::WaitStatement ||
            st.parent == SyntaxKind::TimingControlStatement || st.parent == SyntaxKind::WaitStatement)
            return "timing control";
        // `else if (c)`: one header.
        if (k == TokenKind::IfKeyword && (st.parent == SyntaxKind::ElseClause))
            return "else";
        // A port of a header's port list (ANSI or not) is inside the header
        // item.
        if (st.parent == SyntaxKind::AnsiPortList || st.parent == SyntaxKind::NonAnsiPortList)
            return "ANSI port";
        // `virtual function`, `local int x;`: the item starts at the qualifier.
        if (st.parent == SyntaxKind::ClassMethodDeclaration || st.parent == SyntaxKind::ClassPropertyDeclaration ||
            st.parent == SyntaxKind::ClassMethodPrototype)
            return "class-item qualifier";
        // `module m import p::*; #(...)`: inside the header item, as a port.
        if (st.kind == SyntaxKind::PackageImportDeclaration &&
            (st.parent == SyntaxKind::ModuleHeader || st.parent == SyntaxKind::InterfaceHeader ||
             st.parent == SyntaxKind::ProgramHeader))
            return "header import";
        // `assert property (p);`: slang's empty pass statement is the
        // assertion's own `;`.
        if (st.kind == SyntaxKind::EmptyStatement && st.parent == SyntaxKind::ActionBlock)
            return "assertion's null action";
        // `bind target m u (...);`: one item, the instantiation inside.
        if (st.parent == SyntaxKind::BindDirective)
            return "bind instantiation";
    }
    return "";
}

// The stream as slang compiled it: a code token in a conditional branch
// slang left out (absent from its tokens, and no macro's) is dropped, and the
// conditional directives are resolved -- a branch run that holds slang's
// branches.
svfmt::TokenStream active_stream(const svfmt::TokenStream& full, const std::map<size_t, Owner>& owners) {
    using SK = slang::syntax::SyntaxKind;
    svfmt::TokenStream out;
    int depth = 0;
    size_t macro_args_end = svfmt::npos;
    for (size_t i = 0; i < full.size(); ++i) {
        svfmt::Tok t = full[i];
        if (svfmt::is_conditional_preprocessor_directive(t)) {
            const SK dk = t.lex.directive_kind;
            if (dk == SK::IfDefDirective || dk == SK::IfNDefDirective)
                ++depth;
            else if (dk == SK::EndIfDirective && depth > 0)
                --depth;
            t.lex.branch_resolved = true;
            out.push_back(std::move(t));
            continue;
        }
        if (t.lex.kind == TokenKind::MacroUsage && svfmt::is_code_token(t)) {
            const size_t open = svfmt::next_code(full, i + 1, full.size());
            if (open != svfmt::npos && full[open].lex.kind == TokenKind::OpenParenthesis &&
                full[open].immutable.syntax.matching_token != svfmt::npos)
                macro_args_end = full[open].immutable.syntax.matching_token;
        }
        const bool in_macro = t.lex.kind == TokenKind::MacroUsage || (macro_args_end != svfmt::npos && i <= macro_args_end);
        if (depth > 0 && svfmt::is_code_token(t) && !in_macro && !t.lex.is_table_row &&
            owners.find(t.lex.range.start().offset()) == owners.end())
            continue;
        out.push_back(std::move(t));
    }
    return out;
}

} // namespace

TEST_CASE("items agree with slang statement and member starts", "[formatter][cst-oracle]") {
    std::vector<std::string> mismatches;
    std::map<std::string, int> classes;
    int checked_files = 0, checked_external = 0, compared = 0, slang_starts = 0, our_starts = 0, macro_items = 0,
        unclassified = 0, merged_files = 0;
    for (const lvtest::CorpusFile& f : lvtest::corpus()) {
        const lvtest::CorpusTree parsed = lvtest::parse_corpus_file(f);
        if (!parsed.clean)
            continue;
        const auto& tree = parsed.tree;
        ++checked_files;
        checked_external += f.external;
        std::map<size_t, Owner> owners;
        collect(tree->root(), tree->sourceManager(), parsed.buffer, owners);
        std::map<size_t, std::vector<Start>> starts;
        collect_starts(tree->root(), tree->sourceManager(), parsed.buffer, starts);

        FormatOptions opts;
        svfmt::TokenStream full = svfmt::TokenCollector(f.text, opts).collect();
        // The merged stream as format_tokens() leaves it: a file with
        // conditional directives holds the facts each token's owning run
        // gave it.
        svfmt::TokenStream merged = full;
        svfmt::format_tokens(merged, opts);
        svfmt::SyntaxPass{}.run(full);  // matching tokens for active_stream()
        // The stream slang compiled, as one run would see it.
        svfmt::TokenStream active = active_stream(full, owners);
        svfmt::SyntaxPass{}.run(active);
        const bool has_runs = !svfmt::branch_runs(full).empty();
        for (const svfmt::TokenStream* stream : {&active, &merged}) {
            // A file without a conditional directive takes one run: its merged
            // stream is that run.
            if (stream == &merged && !has_runs)
                continue;
            const bool is_merged = stream == &merged;
            merged_files += is_merged;
            const svfmt::TokenStream& tokens = *stream;
            for (size_t i = 0; i < tokens.size(); ++i) {
                const svfmt::Tok& t = tokens[i];
                if (!svfmt::is_code_token(t) || !t.lex.range.start().valid())
                    continue;
                if (t.lex.kind == TokenKind::MacroUsage) {
                    // A macro item's `` `M ``: slang starts on its expansion.
                    macro_items += t.immutable.syntax.starts_item;
                    continue;
                }
                const size_t off = t.lex.range.start().offset();
                const auto it = owners.find(off);
                if (it == owners.end() || it->second.kind != t.lex.kind)
                    continue;
                ++compared;
                const auto st = starts.find(off);
                const bool theirs = st != starts.end();
                const bool ours = t.immutable.syntax.starts_item;
                slang_starts += theirs;
                our_starts += ours;
                if (ours == theirs)
                    continue;
                const std::string found = start_difference(tokens, i, theirs ? &st->second : nullptr, it->second);
                const std::string cls = found.empty() || !is_merged ? found : "merged: " + found;
                if (!cls.empty()) {
                    // LAZYVERILOG_ITEMS_ORACLE_REPORT prints a few of each class.
                    if (++classes[cls] <= 3 && std::getenv("LAZYVERILOG_ITEMS_ORACLE_REPORT")) {
                        const size_t line =
                            1 + static_cast<size_t>(std::count(f.text.begin(), f.text.begin() + off, '\n'));
                        std::printf("sample %s: `%s` %s:%zu\n", cls.c_str(), t.lex.text.c_str(), f.name.c_str(), line);
                    }
                    continue;
                }
                ++unclassified;
                if (mismatches.size() >= 80 && !std::getenv("LAZYVERILOG_ITEMS_ORACLE_REPORT"))
                    continue;
                const size_t line = 1 + static_cast<size_t>(std::count(f.text.begin(), f.text.begin() + off, '\n'));
                const size_t bol = f.text.rfind('\n', off == 0 ? 0 : off - 1);
                const size_t eol = f.text.find('\n', off);
                const size_t from = bol == std::string::npos ? 0 : bol + 1;
                std::string kinds;
                if (theirs)
                    for (const Start& s : st->second)
                        kinds += std::string(slang::syntax::toString(s.kind)) + " in " +
                                 std::string(slang::syntax::toString(s.parent)) + "; ";
                mismatches.push_back(std::string(is_merged ? "merged: " : "") +
                                     (ours ? "starts_item, slang no start" : "slang start, no starts_item") +
                                     ": `" + t.lex.text + "` " + f.name + ":" + std::to_string(line) + " [" + kinds +
                                     "item " + std::to_string(static_cast<int>(t.immutable.syntax.item_kind)) + "]: " +
                                     f.text.substr(from, (eol == std::string::npos ? f.text.size() : eol) - from));
            }
        }
    }
    std::string summary = "files " + std::to_string(checked_files) + " (external " + std::to_string(checked_external) +
                          ", merged streams " + std::to_string(merged_files) + "), tokens compared " +
                          std::to_string(compared) + ", slang starts " +
                          std::to_string(slang_starts) + ", starts_item " + std::to_string(our_starts) +
                          ", macro items " + std::to_string(macro_items) + ", outside every class " +
                          std::to_string(unclassified) + "\n";
    for (const auto& [cls, n] : classes)
        summary += "  " + cls + ": " + std::to_string(n) + "\n";
    std::string text;
    for (size_t m = 0; m < mismatches.size() && m < 80; ++m)
        text += mismatches[m] + "\n";
    if (std::getenv("LAZYVERILOG_ITEMS_ORACLE_REPORT")) {
        std::printf("%s", summary.c_str());
        for (const auto& m : mismatches)
            std::printf("%s\n", m.c_str());
    }
    INFO(summary);
    INFO(text);
    CHECK(checked_files - checked_external >= 80);
    // Repo files with conditional directives check the copied facts too.
    CHECK(merged_files > 0);
    CHECK(mismatches.empty());
}

namespace {

// How deep the grammar puts each source token: the blocks open around it,
// and the brace-less bodies it is in; and whether a design unit is open
// there.  What SyntaxFacts::block_level and in_outer_unit are on code that
// parses.
struct Level {
    int depth;
    bool in_unit;
};
class Levels {
public:
    Levels(const slang::SourceManager& sm, slang::BufferID buffer, std::map<size_t, Level>& out)
        : sm_(sm), buffer_(buffer), out_(out) {}

    void walk(const SyntaxNode& node) {
        const int around = level_;
        // A property's `case` inside parentheses (`assert property (case (s)
        // 1: a; endcase)`) is an operator the formatter lays out inline, no
        // block (is_property_operator_keyword()).
        const bool inline_case = node.kind == SyntaxKind::CasePropertyExpr && parens_ > 0;
        const bool block = opens_block(node) && !inline_case;
        if (block)
            blocks_.push_back({&node, around, false, false});
        for (size_t i = 0; i < node.getChildCount(); ++i) {
            if (const SyntaxNode* child = node.childNode(i)) {
                const int before = level_;
                if (is_bare_body(node, *child) || is_property_item_body(node, i))
                    ++level_;
                const int body = level_;
                walk(*child);
                // A unit's keyword is in its header: the level it opened
                // lasts past the header.
                level_ = level_ > body && !blocks_.empty() && blocks_.back().open ? level_ - (body - before) : before;
                continue;
            }
            // A property `case` item's own `;` ends its body, as a
            // statement's is in the statement.
            const slang::parsing::Token tok = node.childToken(i);
            const bool ends_body = tok.kind == TokenKind::Semicolon && is_property_case_item(node.kind) && parens_ == 0;
            level_ += ends_body;
            token(tok, node);
            level_ -= ends_body;
        }
        if (block)
            blocks_.pop_back();
        // A header hands the level its keyword opened to the unit around it.
        const bool header = !block && !blocks_.empty() && blocks_.back().open && level_ > around &&
                            (is_unit_header(node.kind) || node.kind == SyntaxKind::FunctionPrototype);
        if (!header)
            level_ = around;
    }

private:
    struct Block {
        const SyntaxNode* node;
        int level;  // around it
        bool open;  // past its opening keyword, before its closer
        bool closed;
    };

    static bool is_unit_header(SyntaxKind k) {
        return k == SyntaxKind::ModuleHeader || k == SyntaxKind::InterfaceHeader || k == SyntaxKind::ProgramHeader ||
               k == SyntaxKind::PackageHeader;
    }
    static bool is_opener(TokenKind k, const SyntaxNode& block) {
        switch (k) {
        case TokenKind::BeginKeyword: case TokenKind::ForkKeyword: case TokenKind::CaseKeyword:
        case TokenKind::CaseXKeyword: case TokenKind::CaseZKeyword: case TokenKind::RandCaseKeyword:
        case TokenKind::RandSequenceKeyword: case TokenKind::GenerateKeyword: case TokenKind::ClassKeyword:
        case TokenKind::CheckerKeyword: case TokenKind::ConfigKeyword: case TokenKind::PrimitiveKeyword:
        case TokenKind::TableKeyword: case TokenKind::FunctionKeyword: case TokenKind::TaskKeyword:
        case TokenKind::CoverGroupKeyword: case TokenKind::PropertyKeyword: case TokenKind::SequenceKeyword:
        case TokenKind::ClockingKeyword: case TokenKind::SpecifyKeyword: return true;
        case TokenKind::OpenBrace: return is_brace_block(block.kind);
        // `interface class c;` opens at its `class`.
        default: return is_unit_keyword(k) && block.kind != SyntaxKind::ClassDeclaration;
        }
    }
    static bool is_brace_block(SyntaxKind k) {
        return k == SyntaxKind::StructType || k == SyntaxKind::UnionType || k == SyntaxKind::ConstraintBlock ||
               k == SyntaxKind::Coverpoint || k == SyntaxKind::CoverCross || k == SyntaxKind::RsCodeBlock;
    }
    static bool is_unit(SyntaxKind k) {
        return k == SyntaxKind::ModuleDeclaration || k == SyntaxKind::InterfaceDeclaration ||
               k == SyntaxKind::ProgramDeclaration || k == SyntaxKind::PackageDeclaration ||
               k == SyntaxKind::ClassDeclaration || k == SyntaxKind::CheckerDeclaration ||
               k == SyntaxKind::ConfigDeclaration || k == SyntaxKind::UdpDeclaration ||
               k == SyntaxKind::ExternModuleDecl;
    }
    static bool opens_block(const SyntaxNode& n) {
        switch (n.kind) {
        case SyntaxKind::ModuleDeclaration: case SyntaxKind::InterfaceDeclaration:
        case SyntaxKind::ProgramDeclaration: case SyntaxKind::PackageDeclaration: case SyntaxKind::ClassDeclaration:
        case SyntaxKind::CheckerDeclaration: case SyntaxKind::ConfigDeclaration: case SyntaxKind::UdpDeclaration:
        case SyntaxKind::UdpBody: case SyntaxKind::FunctionDeclaration: case SyntaxKind::TaskDeclaration:
        case SyntaxKind::SequentialBlockStatement: case SyntaxKind::ParallelBlockStatement:
        case SyntaxKind::GenerateBlock: case SyntaxKind::GenerateRegion: case SyntaxKind::CaseStatement:
        case SyntaxKind::CaseGenerate: case SyntaxKind::CasePropertyExpr: case SyntaxKind::RandCaseStatement:
        case SyntaxKind::RandSequenceStatement: case SyntaxKind::CovergroupDeclaration:
        case SyntaxKind::PropertyDeclaration: case SyntaxKind::SequenceDeclaration:
        case SyntaxKind::ClockingDeclaration: case SyntaxKind::SpecifyBlock:
        // No body, but its header's lines stand as a module's do.
        case SyntaxKind::ExternModuleDecl: return true;
        default: return is_brace_block(n.kind);
        }
    }
    static bool is_property_case_item(SyntaxKind k) {
        return k == SyntaxKind::StandardPropertyCaseItem || k == SyntaxKind::DefaultPropertyCaseItem;
    }
    // Is child `i` the property a property `case` item owns: the node before
    // its `;`, not a label?
    bool is_property_item_body(const SyntaxNode& node, size_t i) const {
        if (!is_property_case_item(node.kind) || parens_ > 0)
            return false;
        for (size_t k = i + 1; k < node.getChildCount(); ++k)
            if (node.childNode(k) || (node.childToken(k) && node.childToken(k).kind != TokenKind::Semicolon))
                return false;
        return true;
    }
    // The construct a body holds, its delay or event control aside.
    static bool is_block_body(const SyntaxNode& n) {
        return is_block_statement(n.kind) || n.kind == SyntaxKind::ConstraintBlock;
    }
    static bool comment_before(const SyntaxNode& n) {
        for (const auto& trivia : n.getFirstToken().trivia())
            if (trivia.kind == slang::parsing::TriviaKind::LineComment ||
                trivia.kind == slang::parsing::TriviaKind::BlockComment)
                return true;
        return false;
    }
    // Is `child` the brace-less body `node` owns?
    static bool is_bare_body(const SyntaxNode& node, const SyntaxNode& child) {
        if (is_block_body(child))
            return false;
        const bool body = slang::syntax::StatementSyntax::isKind(child.kind) ||
                          slang::syntax::MemberSyntax::isKind(child.kind) ||
                          slang::syntax::ConstraintItemSyntax::isKind(child.kind);
        if (!body)
            return false;
        switch (node.kind) {
        // `else if (c)` is one header; with a comment between the two, the
        // `if` starts a line, the `else`'s body.
        case SyntaxKind::ElseClause:
            return (child.kind != SyntaxKind::ConditionalStatement && child.kind != SyntaxKind::IfGenerate) ||
                   comment_before(child);
        case SyntaxKind::ElseConstraintClause:
            return child.kind != SyntaxKind::ConditionalConstraint || comment_before(child);
        case SyntaxKind::ConditionalStatement: case SyntaxKind::IfGenerate: case SyntaxKind::ConditionalConstraint:
        case SyntaxKind::LoopGenerate: case SyntaxKind::LoopConstraint: case SyntaxKind::ForLoopStatement:
        case SyntaxKind::LoopStatement: case SyntaxKind::ForeachLoopStatement: case SyntaxKind::ForeverStatement:
        case SyntaxKind::DoWhileStatement: case SyntaxKind::StandardCaseItem: case SyntaxKind::DefaultCaseItem:
        case SyntaxKind::PatternCaseItem: case SyntaxKind::RandCaseItem: return true;
        case SyntaxKind::AlwaysBlock: case SyntaxKind::AlwaysCombBlock: case SyntaxKind::AlwaysFFBlock:
        case SyntaxKind::AlwaysLatchBlock: case SyntaxKind::InitialBlock: case SyntaxKind::FinalBlock:
            return child.kind != SyntaxKind::TimingControlStatement;
        // `always @(e)` / `x = 1;`: the event control is the header's.
        case SyntaxKind::TimingControlStatement:
            return node.parent && slang::syntax::ProceduralBlockSyntax::isKind(node.parent->kind);
        default: return false;
        }
    }

    void token(const slang::parsing::Token& tok, const SyntaxNode& owner) {
        if (!tok)
            return;
        Block* b = blocks_.empty() ? nullptr : &blocks_.back();
        // A block's closer, and its `: name`, stand with its opener.
        if (b && b->open && b->node == &owner && !is_opener(tok.kind, owner) && closes(tok.kind)) {
            level_ = b->level;
            b->open = false;
            b->closed = true;
        }
        Level level{level_, false};
        for (const Block& u : blocks_)
            level.in_unit = level.in_unit || (u.open && is_unit(u.node->kind));
        // A header's own `#` and port list `(` stand with its keyword, its
        // `import` one level in (SyntaxFacts::block_level).
        const SyntaxNode* header = owner.parent && is_unit_header(owner.parent->kind) ? owner.parent : nullptr;
        if (header && (tok.kind == TokenKind::ImportKeyword || tok.kind == TokenKind::Hash ||
                       (tok.kind == TokenKind::OpenParenthesis && owner.kind != SyntaxKind::ParameterPortList))) {
            const bool unit = b && b->open && is_unit(b->node->kind) && header->parent == b->node;
            level.depth = (unit ? b->level : level_) + (tok.kind == TokenKind::ImportKeyword ? 1 : 0);
            level.in_unit = false;
            for (const Block& u : blocks_)
                level.in_unit = level.in_unit || (u.open && is_unit(u.node->kind) && u.node != header->parent);
        }
        parens_ += (tok.kind == TokenKind::OpenParenthesis) - (tok.kind == TokenKind::CloseParenthesis);
        const slang::SourceLocation loc = tok.location();
        if (!tok.isMissing() && !sm_.isMacroLoc(loc) && sm_.isFileLoc(loc) && loc.buffer() == buffer_)
            out_[loc.offset()] = level;
        if (b && !b->open && !b->closed && is_opener(tok.kind, *b->node)) {
            b->open = true;
            ++level_;
        }
    }
    static bool closes(TokenKind k) {
        return k == TokenKind::CloseBrace || svfmt::has_trait(k, svfmt::ClosesBlock) ||
               svfmt::has_trait(k, svfmt::OuterClose);
    }

    const slang::SourceManager& sm_;
    slang::BufferID buffer_;
    std::map<size_t, Level>& out_;
    int level_ = 0;
    int parens_ = 0; // `(` open here
    std::vector<Block> blocks_;
};

struct LevelCheck {
    std::map<std::string, int> kinds;
    std::string text;
    int files = 0, compared = 0, mismatches = 0;

    void file(const lvtest::CorpusFile& f) {
        const lvtest::CorpusTree parsed = lvtest::parse_corpus_file(f);
        if (!parsed.clean)
            return;
        ++files;
        const auto& tree = parsed.tree;
        std::map<size_t, Owner> owners;
        collect(tree->root(), tree->sourceManager(), parsed.buffer, owners);
        std::map<size_t, Level> levels;
        Levels(tree->sourceManager(), parsed.buffer, levels).walk(tree->root());

        svfmt::TokenStream full = svfmt::TokenCollector(f.text, FormatOptions{}).collect();
        svfmt::SyntaxPass{}.run(full);
        svfmt::TokenStream tokens = active_stream(full, owners);
        svfmt::SyntaxPass{}.run(tokens);
        svfmt::TokenStream flat = tokens;
        FormatOptions flat_opts;
        flat_opts.default_indent_level_inside_outmost_block = 0;
        const int flat_indent = flat_opts.indent_size;
        svfmt::IndentPass(flat_opts).run_blocks(flat);
        for (size_t i = 0; i < tokens.size(); ++i) {
            const svfmt::Tok& t = tokens[i];
            if (!svfmt::is_code_token(t) || !t.lex.range.start().valid() || t.lex.kind == TokenKind::MacroUsage)
                continue;
            const size_t off = t.lex.range.start().offset();
            const auto it = levels.find(off);
            if (it == levels.end() || owners.at(off).kind != t.lex.kind)
                continue;
            ++compared;
            // Both facts, as the indent reads them: at the option's two
            // values (IndentPass::run_blocks()).
            const int ours[] = {t.immutable.syntax.block_level, flat[i].mutable_.indent.base_indent / flat_indent};
            const int theirs[] = {it->second.depth, it->second.depth - (it->second.in_unit ? 1 : 0)};
            if (ours[0] == theirs[0] && ours[1] == theirs[1])
                continue;
            ++mismatches;
            const Owner& o = owners.at(off);
            const std::string kind = std::string(slang::syntax::toString(o.owner)) + " in " +
                                     std::string(slang::syntax::toString(o.grandparent));
            if (++kinds[kind] <= 2)
                text += f.name + ":" +
                        std::to_string(1 + std::count(f.text.begin(), f.text.begin() + static_cast<long>(off), '\n')) +
                        " `" + t.lex.text + "` " + kind + ": block_level " + std::to_string(ours[0]) + ", at option 0 " +
                        std::to_string(ours[1]) + "; slang " + std::to_string(theirs[0]) + ", " +
                        std::to_string(theirs[1]) + "\n";
        }
    }
    std::string report() const {
        std::string out = "files " + std::to_string(files) + ", tokens " + std::to_string(compared) + ", mismatches " +
                          std::to_string(mismatches) + "\n" + text;
        for (const auto& [kind, n] : kinds)
            out += "  " + kind + ": " + std::to_string(n) + "\n";
        return out;
    }
};

} // namespace

TEST_CASE("block levels agree with slang's nesting", "[formatter][cst-oracle]") {
    LevelCheck check;
    for (const lvtest::CorpusFile& f : lvtest::corpus())
        check.file(f);
    INFO(check.report());
    CHECK(check.files >= 80);
    CHECK(check.compared > 10000);
    CHECK(check.mismatches == 0);
}

// Constructs the repo's corpus does not hold.
TEST_CASE("block levels agree with slang's nesting: rare constructs", "[formatter][cst-oracle]") {
    const std::pair<const char*, const char*> inputs[] = {
        {"a property's case",
         "module m;\nproperty p;\n@(posedge clk) case (s)\n1, 2: a;\n3: a |-> b;\n"
         "4: case (t) 1: a |-> b; default: c; endcase;\n5: case (t) 1: a; endcase // c\n;\n"
         "default: if (a) b else c;\nendcase // c\n;\nendproperty\nendmodule\n"},
        {"a property's case in parentheses",
         "module m;\na1: assert property (@(posedge clk) case (s) 1: a; default: b; endcase);\nendmodule\n"},
        {"randsequence code blocks",
         "module m;\ninitial begin\nrandsequence (main)\nmain : first second;\nfirst : { x = 1; };\n"
         "second : { if (a) x = 1; else begin y = 2; end for (int i = 0; i < 2; i++) w = i; };\n"
         "endsequence\nend\nendmodule\n"},
        {"delays", "module m;\ninitial #1 x = 1;\ninitial ##1 x = 1;\nalways @(e) #1 x = 1;\ninitial begin\n##1 x = 1;\n#1 y = 1;\n"
                   "if (a) ##1 x = 1;\nend\nendmodule\n"},
        {"extern module", "extern module m import p::*; #(int A = 1) (input a);\nextern interface i;\n"
                          "extern interface j import p::*; #(int A = 1) (input a);\nmodule n;\n"
                          "endmodule\n"},
        {"interface class", "interface class c;\npure virtual function void f();\nendclass\n"
                            "package p;\ninterface class d extends c;\nendclass\nendpackage\n"},
    };
    for (const auto& [name, src] : inputs) {
        LevelCheck check;
        check.file({name, src});
        INFO(name << ": " << check.report());
        CHECK(check.files == 1); // slang reads it without an error
        CHECK(check.compared > 10);
        CHECK(check.mismatches == 0);
    }
}
