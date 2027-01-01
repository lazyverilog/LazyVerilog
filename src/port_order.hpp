#pragma once

#include "syntax_index.hpp"

#include <slang/syntax/SyntaxFwd.h>
#include <slang/text/SourceLocation.h>

#include <optional>
#include <string_view>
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

/// The `ifdef family directives before @p token that skip code there.
std::vector<slang::SourceLocation> skipped_branches(const slang::parsing::Token& token);

/// Whether a branch skipped before @p token declares a port in a module's body.
bool skips_port_declaration(const slang::parsing::Token& token);

/// Whether an `ifdef picks the module @p statement instantiates: a branch that
/// covers its name ends only after it.  Looks up to @p end, the `(` of an
/// instance.  A chain around the parameters or the instance name is not one.
bool module_name_is_conditional(const slang::syntax::HierarchyInstantiationSyntax& statement,
                                const slang::parsing::Token& end);

/// Whether @p text has a comment that turns synthesis off or on, in upper or
/// lower case.  What it encloses depends on the order of the lines around it.
bool has_synthesis_pragma(std::string_view text);

/// File locations of the errors @p tree was parsed with, a macro's at its usage.
std::vector<slang::SourceLocation> parse_error_locations(const slang::syntax::SyntaxTree& tree);

/// Where a module's name is written.
struct ModuleNameSite {
    std::string_view name;
    slang::SourceLocation location;
};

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

    /// The modules, interfaces and programs `ifdef branches that were not taken
    /// declare: another build may have those instead.
    const std::vector<ModuleNameSite>& skipped_modules() const { return skipped_modules_; }

private:
    void note_disabled_modules(const slang::syntax::MemberSyntax& member);
    void note_disabled_modules(const slang::parsing::Token& token);

    const slang::SourceManager& sm_;
    std::vector<slang::SourceLocation> errors_;
    std::vector<ModuleNameSite> skipped_modules_;
    std::vector<ModuleNameSite> taken_modules_;
};
