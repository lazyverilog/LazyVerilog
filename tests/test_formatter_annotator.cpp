// The keyword table SyntaxPass hands out (src/features/formatter_token.hpp).
// Each bit must keep the membership of the set it replaced.

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_message.hpp>

#include "features/formatter_token.hpp"

#include <initializer_list>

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
           TK::TriRegKeyword, TK::WAndKeyword, TK::WOrKeyword, TK::UWireKeyword, TK::Supply0Keyword,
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
           TK::WaitKeyword, TK::At, TK::Hash, TK::RandSequenceKeyword});
    check(ClosesHeaderOwner, "ClosesHeaderOwner",
          {TK::IfKeyword, TK::ForKeyword, TK::ForeachKeyword, TK::WhileKeyword, TK::RepeatKeyword,
           TK::ForeverKeyword, TK::CaseKeyword, TK::CaseXKeyword, TK::CaseZKeyword, TK::WaitKeyword, TK::At,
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
