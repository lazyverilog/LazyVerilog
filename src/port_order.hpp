#pragma once

#include "syntax_index.hpp"

#include <slang/syntax/SyntaxFwd.h>
#include <slang/syntax/SyntaxNode.h>
#include <slang/text/SourceLocation.h>

#include <optional>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace slang {
class SourceManager;
namespace parsing {
class Token;
}
namespace syntax {
class SyntaxTree;
}
}

/// @p name without the `\` of an escaped identifier.
inline std::string_view bare_port_name(std::string_view name) {
    return name.starts_with('\\') ? name.substr(1) : name;
}

/// Where @p location is in @p buffer: the usage of the macro it was expanded
/// from, the `include it was read through.  Nullopt when it is not in there.
std::optional<size_t> offset_in_buffer(const slang::SourceManager& sm,
                                       slang::SourceLocation location, slang::BufferID buffer);

/// Whether @p token follows an `ifdef family directive (`ifdef .. `endif).
bool follows_conditional_directive(const slang::parsing::Token& token);

/// File locations of the errors @p tree was parsed with, a macro's at its usage.
std::vector<slang::SourceLocation> parse_error_locations(const slang::syntax::SyntaxTree& tree);

/// Reads the port order of the modules of one tree.  See PortOrder.
///
/// A positional connection list says nothing about the ports it means, so an
/// order read wrong connects the wrong port and still compiles.  Whatever makes
/// the header's list differ from what is written, or from one build to the
/// next, is reported as a status rather than guessed around.
class PortOrderReader {
public:
    explicit PortOrderReader(const slang::syntax::SyntaxTree& tree);

    PortOrder read(const slang::syntax::ModuleDeclarationSyntax& module) const;

private:
    void
    note_disabled_modules(const slang::syntax::SyntaxList<slang::syntax::MemberSyntax>& members);
    void note_disabled_modules(const slang::parsing::Token& token);

    const slang::SourceManager& sm_;
    std::vector<slang::SourceLocation> errors_;
    // Modules an `ifdef branch that was not taken declares.
    std::unordered_set<std::string_view> disabled_modules_;
};
