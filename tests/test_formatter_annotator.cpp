// The keyword table SyntaxPass hands out (src/features/formatter_token.hpp).
// Each bit must keep the membership of the set it replaced.

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_message.hpp>

#include "config.hpp"
#include "features/formatter_lexer.hpp"
#include "features/formatter_branches.hpp"
#include "features/formatter_passes.hpp"
#include "features/formatter_renderer.hpp"
#include "features/formatter_token.hpp"

#include <initializer_list>
#include <string>

namespace {

using svfmt::KeywordTrait;
using TK = slang::parsing::TokenKind;

bool in(TK k, std::initializer_list<TK> set) {
    for (TK s : set)
        if (s == k)
            return true;
    return false;
}

// Every TokenKind value, from 0 to the last enumerator.
constexpr int kLastKind = static_cast<int>(TK::LineContinuation);

void check(KeywordTrait bit, const char* name, std::initializer_list<TK> set) {
    for (int v = 0; v <= kLastKind; ++v) {
        const TK k = static_cast<TK>(v);
        INFO(name << " for token kind " << v);
        REQUIRE(svfmt::has_trait(k, bit) == in(k, set));
    }
}

} // namespace

TEST_CASE("annotator: keyword traits match the sets they replace", "[formatter][annotator]") {
    using enum KeywordTrait;
    check(ControlWithHeader, "ControlWithHeader",
          {TK::IfKeyword, TK::ForKeyword, TK::ForeachKeyword, TK::WhileKeyword, TK::CaseKeyword,
           TK::CaseXKeyword, TK::CaseZKeyword, TK::RepeatKeyword});
    check(SingleStatementControl, "SingleStatementControl",
          {TK::IfKeyword, TK::ForKeyword, TK::ForeachKeyword, TK::WhileKeyword, TK::RepeatKeyword,
           TK::ForeverKeyword});
    check(OpensBlock, "OpensBlock",
          {TK::BeginKeyword, TK::ClassKeyword, TK::FunctionKeyword, TK::TaskKeyword, TK::CaseKeyword,
           TK::CaseXKeyword, TK::CaseZKeyword, TK::OpenBrace, TK::GenerateKeyword, TK::CoverGroupKeyword,
           TK::PropertyKeyword, TK::SequenceKeyword, TK::CheckerKeyword, TK::ClockingKeyword,
           TK::ConfigKeyword, TK::PrimitiveKeyword, TK::SpecifyKeyword, TK::TableKeyword, TK::ForkKeyword,
           TK::RandCaseKeyword, TK::RandSequenceKeyword});
    check(ClosesBlock, "ClosesBlock",
          {TK::EndKeyword, TK::EndClassKeyword, TK::EndFunctionKeyword, TK::EndTaskKeyword,
           TK::EndCaseKeyword, TK::CloseBrace, TK::EndGenerateKeyword, TK::EndGroupKeyword,
           TK::EndPropertyKeyword, TK::EndSequenceKeyword, TK::EndCheckerKeyword, TK::EndClockingKeyword,
           TK::EndConfigKeyword, TK::EndPrimitiveKeyword, TK::EndSpecifyKeyword, TK::EndTableKeyword,
           TK::JoinKeyword, TK::JoinAnyKeyword, TK::JoinNoneKeyword});
    check(OuterOpen, "OuterOpen",
          {TK::ModuleKeyword, TK::InterfaceKeyword, TK::PackageKeyword, TK::MacromoduleKeyword,
           TK::ProgramKeyword});
    check(OuterClose, "OuterClose",
          {TK::EndModuleKeyword, TK::EndInterfaceKeyword, TK::EndPackageKeyword, TK::EndProgramKeyword});
    check(BlockDesignUnitOpen, "BlockDesignUnitOpen",
          {TK::ClassKeyword, TK::CheckerKeyword, TK::PrimitiveKeyword, TK::ConfigKeyword});
    check(ClosesDesignUnit, "ClosesDesignUnit",
          {TK::EndModuleKeyword, TK::EndInterfaceKeyword, TK::EndPackageKeyword, TK::EndProgramKeyword,
           TK::EndClassKeyword, TK::EndCheckerKeyword, TK::EndPrimitiveKeyword, TK::EndConfigKeyword});
    check(UnitLevelSync, "UnitLevelSync",
          {TK::ModuleKeyword, TK::MacromoduleKeyword, TK::PackageKeyword, TK::EndModuleKeyword,
           TK::EndInterfaceKeyword, TK::EndPackageKeyword, TK::EndProgramKeyword, TK::EndClassKeyword,
           TK::EndCheckerKeyword, TK::EndPrimitiveKeyword, TK::EndConfigKeyword, TK::EndFunctionKeyword,
           TK::EndTaskKeyword, TK::AlwaysKeyword, TK::AlwaysCombKeyword, TK::AlwaysFFKeyword,
           TK::AlwaysLatchKeyword, TK::InitialKeyword, TK::FinalKeyword, TK::ProgramKeyword});
    check(ProceduralBlock, "ProceduralBlock",
          {TK::InitialKeyword, TK::FinalKeyword, TK::AlwaysKeyword, TK::AlwaysCombKeyword,
           TK::AlwaysFFKeyword, TK::AlwaysLatchKeyword});
    check(TypeKeyword, "TypeKeyword",
          {TK::LogicKeyword, TK::WireKeyword, TK::RegKeyword, TK::BitKeyword, TK::ByteKeyword,
           TK::ShortIntKeyword, TK::IntKeyword, TK::LongIntKeyword, TK::IntegerKeyword, TK::RealKeyword,
           TK::RealTimeKeyword, TK::ShortRealKeyword, TK::TimeKeyword, TK::StringKeyword,
           TK::CHandleKeyword, TK::EventKeyword, TK::VoidKeyword, TK::SignedKeyword, TK::UnsignedKeyword,
           TK::PackedKeyword});
    check(NetType, "NetType",
          {TK::TriKeyword, TK::Tri0Keyword, TK::Tri1Keyword, TK::TriAndKeyword, TK::TriOrKeyword,
           TK::TriRegKeyword, TK::WAndKeyword, TK::WOrKeyword, TK::UWireKeyword, TK::InterconnectKeyword,
           TK::Supply0Keyword,
           TK::Supply1Keyword});
    check(DeclarationLeading, "DeclarationLeading",
          {TK::LogicKeyword, TK::WireKeyword, TK::RegKeyword, TK::BitKeyword, TK::ByteKeyword,
           TK::ShortIntKeyword, TK::IntKeyword, TK::LongIntKeyword, TK::IntegerKeyword, TK::RealKeyword,
           TK::RealTimeKeyword, TK::ShortRealKeyword, TK::TimeKeyword, TK::StringKeyword,
           TK::CHandleKeyword, TK::EventKeyword, TK::VoidKeyword, TK::SignedKeyword, TK::UnsignedKeyword,
           TK::PackedKeyword, TK::AutomaticKeyword, TK::StaticKeyword, TK::ConstKeyword, TK::RandKeyword,
           TK::RandCKeyword});
    check(DeclarationScope, "DeclarationScope",
          {TK::FunctionKeyword, TK::TaskKeyword, TK::GenerateKeyword, TK::CoverGroupKeyword,
           TK::PropertyKeyword, TK::SequenceKeyword, TK::ClockingKeyword, TK::SpecifyKeyword,
           TK::TableKeyword, TK::ClassKeyword});
    check(StatementHeaderOwner, "StatementHeaderOwner",
          {TK::IfKeyword, TK::ForKeyword, TK::ForeachKeyword, TK::WhileKeyword, TK::RepeatKeyword,
           TK::WaitKeyword, TK::RandSequenceKeyword});
    check(TimingControl, "TimingControl", {TK::At, TK::Hash, TK::DoubleHash});
    check(ClosesHeaderOwner, "ClosesHeaderOwner",
          {TK::IfKeyword, TK::ForKeyword, TK::ForeachKeyword, TK::WhileKeyword, TK::RepeatKeyword,
           TK::ForeverKeyword, TK::CaseKeyword, TK::CaseXKeyword, TK::CaseZKeyword, TK::WaitKeyword, TK::WaitOrderKeyword, TK::At,
           TK::Hash});
    check(GenerateControl, "GenerateControl", {TK::IfKeyword, TK::ForKeyword});
    check(LoopWithHeader, "LoopWithHeader",
          {TK::ForKeyword, TK::ForeachKeyword, TK::WhileKeyword, TK::RepeatKeyword});
    check(OpensCase, "OpensCase",
          {TK::CaseKeyword, TK::CaseXKeyword, TK::CaseZKeyword, TK::RandCaseKeyword});
    check(CaseHeaderBreak, "CaseHeaderBreak",
          {TK::CaseKeyword, TK::CaseXKeyword, TK::CaseZKeyword, TK::RandSequenceKeyword});
    check(QualifiedStatement, "QualifiedStatement",
          {TK::IfKeyword, TK::CaseKeyword, TK::CaseXKeyword, TK::CaseZKeyword});
    check(ConstraintControl, "ConstraintControl", {TK::ForeachKeyword, TK::IfKeyword});
    check(Assertion, "Assertion",
          {TK::AssertKeyword, TK::AssumeKeyword, TK::CoverKeyword, TK::RestrictKeyword, TK::ExpectKeyword});
    check(FinalHostAssertion, "FinalHostAssertion", {TK::AssertKeyword, TK::AssumeKeyword, TK::CoverKeyword});
    check(OpensUnconditionally, "OpensUnconditionally",
          {TK::BeginKeyword, TK::CaseKeyword, TK::CaseXKeyword, TK::CaseZKeyword, TK::RandCaseKeyword,
           TK::RandSequenceKeyword, TK::GenerateKeyword, TK::CoverGroupKeyword, TK::SpecifyKeyword,
           TK::TableKeyword, TK::CheckerKeyword, TK::ConfigKeyword, TK::PrimitiveKeyword,
           TK::PackageKeyword, TK::ProgramKeyword});
    check(StatementSync, "StatementSync",
          {TK::AssignKeyword, TK::BeginKeyword, TK::EndKeyword, TK::GenerateKeyword, TK::EndGenerateKeyword});
    check(ModuleLikeHeader, "ModuleLikeHeader",
          {TK::ModuleKeyword, TK::InterfaceKeyword, TK::MacromoduleKeyword, TK::ProgramKeyword});
    check(ItemBoundary, "ItemBoundary",
          {TK::BeginKeyword, TK::EndKeyword, TK::GenerateKeyword, TK::EndGenerateKeyword, TK::EndTaskKeyword,
           TK::EndFunctionKeyword, TK::EndClockingKeyword, TK::EndGroupKeyword, TK::EndPropertyKeyword,
           TK::EndSequenceKeyword, TK::EndCheckerKeyword, TK::EndSpecifyKeyword, TK::EndClassKeyword,
           TK::EndCaseKeyword, TK::JoinKeyword, TK::JoinAnyKeyword, TK::JoinNoneKeyword,
           TK::EndModuleKeyword, TK::EndInterfaceKeyword, TK::EndProgramKeyword});
    check(GenericCloser, "GenericCloser",
          {TK::EndKeyword, TK::JoinKeyword, TK::JoinAnyKeyword, TK::JoinNoneKeyword, TK::CloseBrace,
           TK::EndCaseKeyword});
    check(PropertyArguments, "PropertyArguments", {TK::PropertyKeyword, TK::SequenceKeyword, TK::ExpectKeyword});
}

namespace {

using svfmt::BracketKind;

// The facts SyntaxPass hands out for `src`.
svfmt::TokenStream facts(const std::string& src) {
    FormatOptions opts;
    svfmt::TokenStream tokens = svfmt::TokenCollector(src, opts).collect();
    svfmt::SyntaxPass{}.run(tokens);
    return tokens;
}

// The bracket kind of the `nth` token spelled `text` (0-based), checked to be
// the same on its partner.
BracketKind kind_at(const svfmt::TokenStream& t, const std::string& text, int nth = 0) {
    for (size_t i = 0; i < t.size(); ++i) {
        if (t[i].lex.text != text || nth-- > 0)
            continue;
        const size_t partner = t[i].immutable.syntax.matching_token;
        INFO("token " << i << " `" << text << "`");
        REQUIRE(partner < t.size());
        REQUIRE(t[partner].immutable.syntax.bracket == t[i].immutable.syntax.bracket);
        return t[i].immutable.syntax.bracket;
    }
    FAIL("no token `" << text << "`");
    return BracketKind::None;
}

// The index of the `nth` token spelled `text` (0-based).
size_t index_of(const svfmt::TokenStream& t, const std::string& text, int nth = 0) {
    for (size_t i = 0; i < t.size(); ++i)
        if (t[i].lex.text == text && nth-- == 0)
            return i;
    FAIL("no token `" << text << "`");
    return 0;
}

} // namespace

TEST_CASE("annotator: bracket kinds", "[formatter][annotator]") {
    CHECK(kind_at(facts("initial x = f(a, b);\n"), "(") == BracketKind::ArgList);
    CHECK(kind_at(facts("module m (input a);\nendmodule\n"), "(") == BracketKind::PortList);
    CHECK(kind_at(facts("module m #(parameter W = 1) ();\nendmodule\n"), "(") == BracketKind::ParameterPorts);
    CHECK(kind_at(facts("function void f(int a);\nendfunction\n"), "(") == BracketKind::SubroutineFormals);

    CHECK(kind_at(facts("assign x = {a, b};\n"), "{") == BracketKind::Concat);
    const auto replication = facts("assign x = {4{a}};\n");
    CHECK(kind_at(replication, "{", 0) == BracketKind::Concat);
    CHECK(kind_at(replication, "{", 1) == BracketKind::Replication);
    CHECK(kind_at(facts("initial x = '{a: 1};\n"), "'{") == BracketKind::Pattern);
    CHECK(kind_at(facts("logic [7:0] x;\n"), "[") == BracketKind::Dimension);
    CHECK(kind_at(facts("assert property (a[*3]);\n"), "[") == BracketKind::Repetition);

    const auto constraint_block = facts("class c;\nconstraint k { x < 4; }\nendclass\n");
    CHECK(svfmt::opens_statement_block(constraint_block[index_of(constraint_block, "{")]));
    CHECK(kind_at(facts("struct packed { logic a; } s;\n"), "{") == BracketKind::StructBody);
    CHECK(kind_at(facts("assign x = (a + b);\n"), "(") == BracketKind::Grouping);
}

namespace {

using svfmt::TokenRole;

// The role of the `nth` token spelled `text` (0-based).
TokenRole role_at(const svfmt::TokenStream& t, const std::string& text, int nth = 0) {
    for (size_t i = 0; i < t.size(); ++i)
        if (t[i].lex.text == text && nth-- == 0)
            return t[i].immutable.syntax.role;
    FAIL("no token `" << text << "`");
    return TokenRole::None;
}

} // namespace

TEST_CASE("annotator: list and body bracket kinds", "[formatter][annotator]") {
    CHECK(kind_at(facts("typedef enum {A, B} e_t;\n"), "{") == BracketKind::EnumBody);
    // `enum {A = {2'b0, 2'b1}}` -- a member value's braces are a concatenation.
    CHECK(kind_at(facts("typedef enum logic [3:0] {A = {2'b0, 2'b1}} e_t;\n"), "{", 1) == BracketKind::Concat);

    // A modport item's own parentheses, after `modport` or the comma at its
    // depth -- not a port expression's `.a(addr)`.
    const auto modport = facts("interface i;\nmodport a (input .p(x)), b (output y);\nendinterface\n");
    CHECK(kind_at(modport, "(", 0) == BracketKind::ModportPorts);
    CHECK(kind_at(modport, "(", 1) == BracketKind::ArgList);
    CHECK(kind_at(modport, "(", 2) == BracketKind::ModportPorts);

    // A constraint's body, a `dist` list and a coverpoint's bins body; the
    // constraint body is still a statement block, the `dist` list is not.
    const auto constraint = facts("class c;\nconstraint k { x dist {0 := 1, 1 := 3}; }\nendclass\n");
    CHECK(kind_at(constraint, "{", 0) == BracketKind::ConstraintBrace);
    CHECK(kind_at(constraint, "{", 1) == BracketKind::ConstraintBrace);
    CHECK(role_at(constraint, "{", 0) == TokenRole::ScopeOpen);
    CHECK(role_at(constraint, "{", 1) == TokenRole::None);
    const auto bins = facts("covergroup g;\ncoverpoint x { bins a = {1}; }\nendgroup\n");
    CHECK(kind_at(bins, "{", 0) == BracketKind::ConstraintBrace);
    CHECK(kind_at(bins, "{", 1) == BracketKind::Concat);
    // A constraint's inline `if (c) {` block is a plain statement block.
    CHECK(kind_at(facts("class c;\nconstraint k { if (a) { x < 4; } }\nendclass\n"), "{", 1) ==
          BracketKind::BraceBlock);

    // The formals of a sequence, property, let, covergroup or checker
    // declaration, like a function's.
    CHECK(kind_at(facts("sequence s(a, b);\na ##1 b;\nendsequence\n"), "(") == BracketKind::SubroutineFormals);
    CHECK(kind_at(facts("property p(a);\na;\nendproperty\n"), "(") == BracketKind::SubroutineFormals);
    CHECK(kind_at(facts("let max(a, b) = a > b ? a : b;\n"), "(") == BracketKind::SubroutineFormals);
    CHECK(kind_at(facts("covergroup cg(int lo);\nendgroup\n"), "(") == BracketKind::SubroutineFormals);
    CHECK(kind_at(facts("checker chk(logic clk);\nendchecker\n"), "(") == BracketKind::SubroutineFormals);
    // A call in a sequence's body is not.
    CHECK(kind_at(facts("sequence s;\nf(a);\nendsequence\n"), "(") == BracketKind::ArgList);
}

TEST_CASE("annotator: parameter ports and header owners", "[formatter][annotator]") {
    // A class's own `#(` declares parameters; a specialization's passes them.
    const auto cls = facts("class c #(type T = int) extends p #(T) implements i #(T);\nendclass\n");
    CHECK(kind_at(cls, "(", 0) == BracketKind::ParameterPorts);
    CHECK(kind_at(cls, "(", 1) == BracketKind::ParamList);
    CHECK(kind_at(cls, "(", 2) == BracketKind::ParamList);
    CHECK(svfmt::is_parameter_list(BracketKind::ParameterPorts));
    // A type's `#(` inside a list of the header is no parameter port list,
    // whatever stands before it.
    const auto inner = facts("class c #(type T = p #(8));\nendclass\n");
    CHECK(kind_at(inner, "(", 0) == BracketKind::ParameterPorts);
    CHECK(kind_at(inner, "(", 1) == BracketKind::ParamList);
    const auto ports = facts("module m #(int W = 8) (output t #(1) a, output f = '{0}, output t #(2) b);\nendmodule\n");
    CHECK(kind_at(ports, "(", 0) == BracketKind::ParameterPorts);
    CHECK(kind_at(ports, "(", 1) == BracketKind::PortList);
    CHECK(kind_at(ports, "(", 2) == BracketKind::ParamList);
    CHECK(kind_at(ports, "(", 3) == BracketKind::ParamList);
    const auto generic = facts("module m (interface a, output t #(1) b);\nendmodule\n");
    CHECK(kind_at(generic, "(", 1) == BracketKind::ParamList);
    // A keyword in a macro's arguments says nothing of the header after them.
    const auto macro = facts("`REG(class, foo)\nmodule m #(int A = 1) (input a);\nendmodule\n");
    CHECK(kind_at(macro, "(", 1) == BracketKind::ParameterPorts);
    // An instance's overrides are an InstanceParams, a parameter list too.
    CHECK(kind_at(facts("module m;\nsub #(.W(8)) u ();\nendmodule\n"), "(") == BracketKind::InstanceParams);
    CHECK(svfmt::is_parameter_list(BracketKind::InstanceParams));

    // A header `import` and the header's `#` know their header keyword.
    const auto hdr = facts("module m import p::*; #(parameter W = 1) (input a);\nimport q::*;\nendmodule\n");
    const size_t module_kw = index_of(hdr, "module");
    CHECK(hdr[index_of(hdr, "import", 0)].immutable.topology.header_keyword == module_kw);
    CHECK(hdr[index_of(hdr, "#")].immutable.topology.header_keyword == module_kw);
    CHECK(hdr[index_of(hdr, "import", 1)].immutable.topology.header_keyword == svfmt::npos);
    const auto delay = facts("module m;\ninitial #(5) x = 1;\nendmodule\n");
    CHECK(delay[index_of(delay, "#")].immutable.topology.header_keyword == svfmt::npos);
}

TEST_CASE("annotator: header_keyword has one writer", "[formatter][annotator]") {
    // mark_header_keywords() alone answers for every `(`, `import` and `#`: no
    // later step adds to what it wrote.
    FormatOptions opts;
    svfmt::TokenStream tokens = svfmt::TokenCollector(
        "module m import p::*; #(parameter W = 1) (input a);\nimport q::*;\nendmodule\n", opts).collect();
    svfmt::mark_header_keywords(tokens);
    const size_t module_kw = index_of(tokens, "module");
    CHECK(tokens[index_of(tokens, "import", 0)].immutable.topology.header_keyword == module_kw);
    CHECK(tokens[index_of(tokens, "#")].immutable.topology.header_keyword == module_kw);
    CHECK(tokens[index_of(tokens, "(", 0)].immutable.topology.header_keyword == module_kw);
    CHECK(tokens[index_of(tokens, "import", 1)].immutable.topology.header_keyword == svfmt::npos);
}

TEST_CASE("annotator: a demoted brace's semicolon is no block item", "[formatter][annotator]") {
    // `{` first reads as a statement block at the `;` that follows it; an
    // unclosed one, dropped at `endmodule`, takes its `;` back.
    const auto cat = facts("module m;\nassign c = {a, b;\nendmodule\n");
    CHECK(role_at(cat, ";", 1) == TokenRole::None);
    CHECK(cat[index_of(cat, "{")].immutable.syntax.bracket == BracketKind::Concat);
    // A closed block inside it keeps its own.
    const auto inner = facts("module m;\nassign c = {a, b, {x; y;};\nendmodule\n");
    CHECK(role_at(inner, ";", 1) == TokenRole::BlockItemSemicolon);
    CHECK(role_at(inner, ";", 2) == TokenRole::BlockItemSemicolon);
    CHECK(role_at(inner, ";", 3) == TokenRole::None);
}

TEST_CASE("annotator: macro arguments, array new, rand join and tagged members", "[formatter][annotator]") {
    const auto macro = facts("module m;\nassign x = `W(8)'d1 + f(2);\nendmodule\n");
    CHECK(role_at(macro, "(", 0) == TokenRole::MacroArguments);
    CHECK(role_at(macro, "(", 1) == TokenRole::None);
    const auto array_new = facts("module m;\ninitial begin q = new[10](a); r = u[3](b); end\nendmodule\n");
    CHECK(role_at(array_new, "(", 0) == TokenRole::ArrayNewInit);
    CHECK(role_at(array_new, "(", 1) == TokenRole::None);
    const auto production = facts("module m;\ninitial randsequence(main)\nmain : rand join (0.5) a b;\n"
                                  "a : { x = 1; };\nb : { x = 2; };\nendsequence\nendmodule\n");
    CHECK(role_at(production, "join") == TokenRole::RandJoin);
    CHECK(role_at(facts("class c;\nrand my_t x;\nendclass\n"), "my_t") == TokenRole::None);
    const auto tagged = facts("module m;\ninitial x = tagged Pair '{1, 2};\nendmodule\n");
    CHECK(role_at(tagged, "Pair") == TokenRole::TaggedMember);
    CHECK(role_at(facts("module m;\ninitial x = Pair'{1, 2};\nendmodule\n"), "Pair") == TokenRole::None);

    // A loop's and a case's header `(`; a call's is neither, nor a
    // property's `case`.
    const auto loop = facts("module m;\ninitial begin for (i = 0; i < 4; i++) begin end\n"
                            "while (c) x = f(1); repeat (2) x = 1; end\nendmodule\n");
    CHECK(role_at(loop, "(", 0) == TokenRole::ForHeaderOpen);
    CHECK(role_at(loop, "(", 1) == TokenRole::LoopHeaderOpen);
    CHECK(role_at(loop, "(", 2) == TokenRole::None);
    CHECK(role_at(loop, "(", 3) == TokenRole::LoopHeaderOpen);
    // An `if`'s header `(`, a property's too; a `case`'s is not one.
    const auto ifs = facts("module m;\ninitial begin if (a) x = 1; else if (b) x = 2; end\n"
                           "a1: assert property (@(posedge c) if (r) s);\nendmodule\n");
    CHECK(role_at(ifs, "(", 0) == TokenRole::IfHeaderOpen);
    CHECK(role_at(ifs, "(", 1) == TokenRole::IfHeaderOpen);
    CHECK(role_at(ifs, "(", 4) == TokenRole::IfHeaderOpen);
    const auto case_header = facts("module m;\ninitial case (s) 1: x = 1; endcase\nendmodule\n");
    CHECK(role_at(case_header, "(") == TokenRole::CaseHeaderOpen);
    const auto property_case =
        facts("module m;\na: assert property (@(posedge c) case (s) 1: a; default: b; endcase);\nendmodule\n");
    CHECK(role_at(property_case, "(", 2) == TokenRole::None);
}

TEST_CASE("annotator: token roles", "[formatter][annotator]") {
    const auto case_item = facts("initial case (s) 1: x = 1; endcase\n");
    CHECK(role_at(case_item, ":") == TokenRole::CaseItemColon);
    CHECK(kind_at(case_item, "(") == BracketKind::ControlHeader);
    CHECK(role_at(facts("initial begin : b end\n"), ":") == TokenRole::BlockNameColon);
    CHECK(role_at(facts("module m;\na_x: assert property (p);\nendmodule\n"), ":") == TokenRole::LabelColon);
    CHECK(role_at(facts("initial x = '{a: 1};\n"), ":") == TokenRole::PatternKeyColon);
    CHECK(role_at(facts("config cfg;\ninstance top.a use lib.cell:cfg;\nendconfig\n"), ":") ==
          TokenRole::UseClauseColon);
    const auto min_typ_max = facts("initial #(1:2:3) x = 1;\n");
    CHECK(role_at(min_typ_max, ":", 0) == TokenRole::MinTypMaxColon);
    CHECK(role_at(min_typ_max, ":", 1) == TokenRole::MinTypMaxColon);
    const auto ternary = facts("assign x = c ? a : b;\n");
    CHECK(role_at(ternary, "?") == TokenRole::TernaryQuestion);
    CHECK(role_at(ternary, ":") == TokenRole::TernaryColon);
    CHECK(role_at(facts("logic [7:0] x;\n"), ":") == TokenRole::RangeColon);
    // A conditional inside a select is still a conditional (spacing_gap
    // spaces it as a range).
    CHECK(role_at(facts("assign x = a[c ? 1 : 0];\n"), ":") == TokenRole::TernaryColon);

    CHECK(role_at(facts("initial #5 x = 1;\n"), "#") == TokenRole::DelayHash);
    CHECK(role_at(facts("module m;\nsub #(8) u();\nendmodule\n"), "#") == TokenRole::ParameterHash);

    const auto event = facts("initial @(posedge clk) x = 1;\n");
    CHECK(role_at(event, "@") == TokenRole::EventControl);
    CHECK(kind_at(event, "(") == BracketKind::EventList);
    CHECK(role_at(facts("covergroup g @(posedge clk);\nendgroup\n"), "@") == TokenRole::SamplingEvent);
    CHECK(role_at(facts("module m;\nclocking cb @(posedge clk);\nendclocking\nendmodule\n"), "@") ==
          TokenRole::SamplingEvent);

    const auto named = facts("module m;\nsub u (.clk(clk), .a(a));\nendmodule\n");
    CHECK(role_at(named, ".", 0) == TokenRole::NamedItemDot);
    CHECK(role_at(named, ".", 1) == TokenRole::NamedItemDot);
    CHECK(role_at(facts("modport mp (input .a(addr));\n"), ".") == TokenRole::NamedItemDot);
    CHECK(role_at(facts("initial if (x matches tagged Valid .n) y = n;\n"), ".") == TokenRole::NamedItemDot);
    CHECK(role_at(facts("initial if (x matches '{a: .v}) y = v;\n"), ".") == TokenRole::NamedItemDot);
    CHECK(role_at(facts("assign x = s.f;\n"), ".") == TokenRole::None);

    const auto stream = facts("assign y = {<<8{x}};\n");
    CHECK(role_at(stream, "<<") == TokenRole::StreamOperator);
    CHECK(kind_at(stream, "{", 0) == BracketKind::Stream);
    CHECK(kind_at(stream, "{", 1) == BracketKind::Concat);
    CHECK(role_at(facts("assign y = a << 2;\n"), "<<") == TokenRole::None);

    const auto loop = facts("initial for (i = 0; i < 4; i++) x = 1;\n");
    CHECK(role_at(loop, ";", 0) == TokenRole::ForHeaderSemicolon);
    CHECK(role_at(loop, ";", 1) == TokenRole::ForHeaderSemicolon);
    CHECK(role_at(loop, ";", 2) == TokenRole::None);
    CHECK(kind_at(loop, "(") == BracketKind::ControlHeader);
    const auto block = facts("class k;\nconstraint c { a; b; }\nendclass\n");
    CHECK(role_at(block, ";", 1) == TokenRole::BlockItemSemicolon);
    CHECK(role_at(block, ";", 2) == TokenRole::BlockItemSemicolon);

    CHECK(kind_at(facts("assign (strong0, weak1) a = b;\n"), "(") == BracketKind::Strength);
    // `q <= repeat (2) @(e) d;` -- the repeat times an assignment; its `(`
    // is no control header.
    CHECK(kind_at(facts("initial q <= repeat (2) @(e) d;\n"), "(", 0) == BracketKind::Grouping);
}

TEST_CASE("annotator: keyword roles", "[formatter][annotator]") {
    CHECK(role_at(facts("initial fork a(); join\n"), "fork") == TokenRole::ForkBlock);
    CHECK(role_at(facts("initial wait fork;\n"), "fork") == TokenRole::None);
    CHECK(role_at(facts("initial x = 1;\n"), "initial") == TokenRole::Process);
    // `always` inside a property is an operator, not a process.
    CHECK(role_at(facts("module m;\nassert property (s_eventually always a);\nendmodule\n"), "always") ==
          TokenRole::None);
    CHECK(role_at(facts("module m;\nassert final (c);\nendmodule\n"), "final") == TokenRole::None);
    const auto property = facts("module m;\nassert property (a |-> if (b) c else d);\nendmodule\n");
    CHECK(role_at(property, "if") == TokenRole::PropertyOperator);
    CHECK(role_at(property, "else") == TokenRole::PropertyOperator);
    CHECK(role_at(facts("initial if (b) c = 1;\n"), "if") == TokenRole::None);
    CHECK(role_at(facts("extern function void f();\n"), "function") == TokenRole::Prototype);
    CHECK(role_at(facts("typedef class c;\n"), "class") == TokenRole::Prototype);
    CHECK(role_at(facts("module m;\nendmodule\n"), "module") == TokenRole::DesignUnitOpen);
    CHECK(role_at(facts("class c;\nendclass\n"), "class") == TokenRole::DesignUnitOpen);
    CHECK(role_at(facts("module m;\nvirtual interface bus v;\nendmodule\n"), "interface") == TokenRole::None);
    CHECK(role_at(facts("initial do x++; while (x < 4);\n"), "while") == TokenRole::DoWhileWhile);
    CHECK(role_at(facts("initial while (x < 4) x++;\n"), "while") == TokenRole::None);
    CHECK(role_at(facts("initial x = repeat (3) @(posedge clk) y;\n"), "repeat") == TokenRole::IntraAssignRepeat);
    CHECK(role_at(facts("initial repeat (3) x++;\n"), "repeat") == TokenRole::None);

    const auto block = facts("initial begin end\n");
    CHECK(role_at(block, "begin") == TokenRole::ScopeOpen);
    CHECK(role_at(block, "end") == TokenRole::ScopeClose);
    CHECK(role_at(facts("function void f();\nendfunction\n"), "function") == TokenRole::ScopeOpen);
    const auto constraint = facts("class c;\nconstraint k { x < 4; }\nendclass\n");
    CHECK(role_at(constraint, "{") == TokenRole::ScopeOpen);
    CHECK(role_at(constraint, "}") == TokenRole::ScopeClose);
    const auto concat = facts("assign x = {a, b};\n");
    CHECK(role_at(concat, "{") == TokenRole::None);
    CHECK(role_at(concat, "}") == TokenRole::None);
    // A struct body is a block, also one holding only macros, with no `;`.
    const auto macro_struct = facts("struct packed { `F } s;\n");
    CHECK(role_at(macro_struct, "{") == TokenRole::ScopeOpen);
    CHECK(role_at(macro_struct, "}") == TokenRole::ScopeClose);
    CHECK(role_at(facts("struct packed { logic a; } s;\n"), "{") == TokenRole::ScopeOpen);
    // A clocking declaration opens a block; a reference to one does not.
    CHECK(role_at(facts("module m;\nclocking cb @(posedge clk);\nendclocking\nendmodule\n"), "clocking") ==
          TokenRole::ScopeOpen);
    CHECK(role_at(facts("module m;\ndefault clocking cb;\nendmodule\n"), "clocking") == TokenRole::None);
}

namespace {

// Every fact SyntaxPass writes, token by token.
void check_same_facts(const svfmt::TokenStream& a, const svfmt::TokenStream& b) {
    REQUIRE(a.size() == b.size());
    for (size_t i = 0; i < a.size(); ++i) {
        INFO("token " << i << " `" << a[i].lex.text << "`");
        const auto& x = a[i].immutable;
        const auto& y = b[i].immutable;
        CHECK(x.syntax.matching_token == y.syntax.matching_token);
        CHECK(x.syntax.enclosing_open == y.syntax.enclosing_open);
        CHECK(x.syntax.bracket == y.syntax.bracket);
        CHECK(x.syntax.role == y.syntax.role);
        CHECK(x.syntax.paren_depth == y.syntax.paren_depth);
        CHECK(x.syntax.bracket_depth == y.syntax.bracket_depth);
        CHECK(x.syntax.brace_depth == y.syntax.brace_depth);
        CHECK(x.syntax.in_expression_bracket == y.syntax.in_expression_bracket);
        CHECK(x.syntax.in_covergroup == y.syntax.in_covergroup);
        CHECK(x.syntax.in_modport == y.syntax.in_modport);
        CHECK(x.syntax.in_clocking_block == y.syntax.in_clocking_block);
        CHECK(x.syntax.in_property_expr == y.syntax.in_property_expr);
        CHECK(x.syntax.in_production == y.syntax.in_production);
        CHECK(x.topology.header_keyword == y.topology.header_keyword);
        CHECK(x.topology.after_subroutine_keyword == y.topology.after_subroutine_keyword);
        CHECK(x.topology.named_item_list == y.topology.named_item_list);
        CHECK(x.comment.role == y.comment.role);
        CHECK(x.comment.ends_item == y.comment.ends_item);
        CHECK(x.comment.source_column == y.comment.source_column);
    }
}

} // namespace

TEST_CASE("annotator: facts never read what a later pass wrote", "[formatter][annotator]") {
    // On the merged branch-run stream SyntaxPass runs over tokens that already
    // hold MacroPass's output (formatter_branches.hpp format_tokens()).
    FormatOptions opts;
    opts.macros.block_begin_like = {"MY_BEGIN"};
    opts.macros.block_end_like = {"MY_END"};
    opts.macros.statement_like = {"MY_STMT"};
    const std::string src = "module m;\ninitial begin\ndo `MY_BEGIN\nx = 1;\ny = 2;\n`MY_END while (c);\n"
                            "do `MY_STMT(x) while (c);\ndo x++; while (c);\nend\nendmodule\n";
    svfmt::TokenStream fresh = svfmt::TokenCollector(src, opts).collect();
    svfmt::SyntaxPass{}.run(fresh);

    SECTION("after the layout passes") {
        svfmt::TokenStream again = svfmt::TokenCollector(src, opts).collect();
        svfmt::run_layout_passes(again, opts);
        svfmt::SyntaxPass{}.run(again);
        check_same_facts(fresh, again);
    }
    SECTION("with every macro decision set") {
        svfmt::TokenStream filled = svfmt::TokenCollector(src, opts).collect();
        for (auto& t : filled) {
            auto& m = t.mutable_.macro;
            m.suppress_alignment = m.suppress_wrapping = true;
        }
        svfmt::SyntaxPass{}.run(filled);
        check_same_facts(fresh, filled);
    }
}

TEST_CASE("annotator: facts after the passes match a fresh run on broader inputs", "[formatter][annotator]") {
    FormatOptions opts;  // the built-in UVM macro roles
    opts.macros.statement_like.push_back("ASSERT");
    opts.macros.statement_like.push_back("FFL");
    opts.macros.block_begin_like.push_back("CG_BEGIN");
    opts.macros.block_end_like.push_back("CG_END");
    const char* const inputs[] = {
        // UVM block and statement macros, a semicolonless `uvm_info, labels
        "class c extends uvm_object;\n`uvm_object_utils_begin(c)\n`uvm_field_int(a, UVM_ALL_ON)\n"
        "`uvm_object_utils_end\ntask t;\nlbl: begin\n`uvm_info(\"a\", \"b\", UVM_LOW)\nx = 1;\nend : lbl\n"
        "do `uvm_info(\"a\", \"b\", UVM_LOW) while (x);\nendtask\nendclass\n",
        // case items with macro labels and statement labels
        "module m;\nalways_comb begin\ncase (s)\n`OP_A: y = 1;\n`OP_B, 2: begin z = 2; end\n"
        "3: lbl: y = 3;\ndefault: `MY_STMT(q)\nendcase\nunique case (t) inside\n[0:3]: y = 0;\nendcase\nend\n"
        "endmodule\n",
        // conditional directives around statements, items and a do-while
        "module m;\n`ifdef A\nassign a = 1;\n`elsif B\nassign a = 2;\n`else\nassign a = 3;\n`endif\n"
        "initial begin\n`ifdef SIM\ndo `MY_STMT(x) while (c);\n`endif\nend\n"
        "`ASSERT(p_a, a |-> b)\n`FFL(q, d, en, clk)\nendmodule\n",
        // semicolonless item macros, a covergroup block macro, constraints
        "module m;\n`ASSERT(p_a, a |-> b)\n`FFL(q, d, en, clk)\nalways_ff @(posedge clk) q <= d;\n"
        "covergroup cg;\n`CG_BEGIN(x)\ncoverpoint a;\n`CG_END\nendgroup\nendmodule\n"
        "class k;\nconstraint c { if (a) { b < 4; } else b > 2; x inside {[1:2]}; }\nendclass\n",
    };
    for (const char* src : inputs) {
        INFO(src);
        svfmt::TokenStream fresh = svfmt::TokenCollector(src, opts).collect();
        svfmt::SyntaxPass{}.run(fresh);

        svfmt::TokenStream laid_out = svfmt::TokenCollector(src, opts).collect();
        svfmt::run_layout_passes(laid_out, opts);
        svfmt::SyntaxPass{}.run(laid_out);
        check_same_facts(fresh, laid_out);

        // format_tokens() ends with SyntaxPass over the merged stream.
        svfmt::TokenStream formatted = svfmt::TokenCollector(src, opts).collect();
        svfmt::format_tokens(formatted, opts);
        check_same_facts(fresh, formatted);
    }
}
