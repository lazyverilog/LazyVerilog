#pragma once

#include "name_resolver.hpp"

#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct DocumentState;

/// The formals of the subroutines of a project.
class FormalsOf {
  public:
    explicit FormalsOf(const names::Project& project) : project_(project) {}
    /// Of @p decl in their order; nothing when it is something else.
    std::optional<std::vector<names::DeclRef>> operator()(names::DeclRef decl);

  private:
    const names::Project& project_;
    /// By scope, of each file asked for.
    std::map<uint32_t, std::unordered_map<names::Id, std::vector<names::DeclRef>>> files_;
};

/// How the source writes what declares a name, for hover, signature help and completion.
/// Each part is read from the file at the place the name graph has for it (names::Text), so
/// an open and a closed file, and every kind of declaration, are read alike.
class DeclarationTexts {
  public:
    /// @p open: the files read from their buffer; the others are read from disk, once.
    DeclarationTexts(const names::Project& project,
                     std::span<const std::shared_ptr<const DocumentState>> open)
        : project_(project), open_(open), formals_of_(project) {}

    /// `input logic [3:0]` of `input logic [3:0] a [2] = 1`.
    std::string head(names::DeclRef decl) { return part(decl, &names::Decl::head); }
    /// `[2]`.
    std::string dimensions(names::DeclRef decl) { return part(decl, &names::Decl::dimensions); }
    /// `1`.
    std::string value(names::DeclRef decl) { return part(decl, &names::Decl::value); }
    /// `input logic [3:0] [2]`.
    std::string type(names::DeclRef decl);
    /// The formals of @p subroutine, each as `int a [2] = 1`.
    std::vector<std::string> formals(names::DeclRef subroutine);

  private:
    struct File {
        std::shared_ptr<const std::string> text; ///< null: it cannot be read
        std::vector<size_t> lines;               ///< where each starts
    };
    const File& file(std::string_view uri);
    std::string part(names::DeclRef decl, names::Text names::Decl::*which);

    const names::Project& project_;
    std::span<const std::shared_ptr<const DocumentState>> open_;
    FormalsOf formals_of_;
    std::map<std::string, File, std::less<>> files_;
};

/// What hover calls @p decl: `port`, `net`, `localparam`.
std::string_view word_for(const names::Project& project, names::DeclRef decl);
