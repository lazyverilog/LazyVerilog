#pragma once

#include "analyzer.hpp"
#include "name_resolver.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

/// Of the text of @p state and of what it `include`s, as it reads them.
std::shared_ptr<const std::vector<names::File>> document_names(const DocumentState& state);

/// Where @p decl is written, in the buffer it is open in if it is one of @p states.
Location location_of(const names::Project& project, names::DeclRef decl,
                     std::span<const std::shared_ptr<const DocumentState>> states);

/// What the name at a place means.
struct NameMeaning {
    std::vector<names::DeclRef> decls;
    bool written{false}; ///< a graph has the name there
    std::string doubt;   ///< why it can be something else than `decls`
};
/// Of @p name, written at its place in the text of @p state.  @p forms: what `.clk,` is
/// taken for, the first that means anything.  In the text of a macro: what it means where
/// a call of that writes it.
NameMeaning meaning_at(const names::Project& project, names::Resolver& resolver,
                       const DocumentState& state, const IdentifierAtPosition& name,
                       std::initializer_list<names::Form> forms);
inline constexpr std::string_view kUndeclaredReceiver =
    "no file declares what stands before it";

/// The name graphs of everything as it is open, and of the index for the rest,
/// with what was found out about them.
struct Analyzer::ProjectNames {
    ProjectNames(std::vector<names::File> files,
                 const std::vector<std::shared_ptr<const DocumentState>>& states,
                 const std::shared_ptr<const std::vector<ExtraIndexInfo>>& extra,
                 std::shared_ptr<const ProjectParseInputs> inputs, MacroSources sources);
    /// Of @p before with the buffers @p states, which are the same ones: @p files are its
    /// files, those that were edited with another graph.
    ProjectNames(std::vector<names::File> files,
                 const std::vector<std::shared_ptr<const DocumentState>>& states,
                 const std::shared_ptr<const std::vector<ExtraIndexInfo>>& extra,
                 const ProjectNames& before);
    /// The same with other files.
    ProjectNames(std::vector<names::File> files, const ProjectNames& other)
        : inputs(other.inputs), project(std::move(files)) {}

    bool is_of(const std::vector<std::shared_ptr<const DocumentState>>& states,
               const std::shared_ptr<const std::vector<ExtraIndexInfo>>& snapshot,
               const std::shared_ptr<const ProjectParseInputs>& now) const;

    /// Whether @p snapshot has the files of `extra`, and the closed ones as they were.
    bool same_closed(const std::vector<std::shared_ptr<const DocumentState>>& states,
                     const std::vector<ExtraIndexInfo>& snapshot) const;
    /// The files of the buffers @p states that have another text than here, as it reads now,
    /// when only that is different: what each `include`s, declares outside of any design
    /// unit and defines is as it was.
    std::optional<std::vector<names::File>>
    edited(const std::vector<std::shared_ptr<const DocumentState>>& states,
           const std::vector<ExtraIndexInfo>& snapshot, const MacroSources& now) const;

    // Not kept alive: a text and its tree are large.
    std::vector<std::weak_ptr<const DocumentState>> open;
    /// Of each what its text says, before macros of other files are expanded.
    std::vector<std::shared_ptr<const std::vector<names::File>>> written;
    std::weak_ptr<const std::vector<ExtraIndexInfo>> extra;
    /// The indexes in `extra`.  Of a file that is open nothing is read there, and storing
    /// what the last edit made of it changes nothing here.
    std::vector<std::weak_ptr<const SyntaxIndex>> indexes;
    /// Of a file by its uri, in `extra`.
    std::shared_ptr<const std::unordered_map<std::string, size_t>> place;
    std::shared_ptr<const ProjectParseInputs> inputs; ///< `File::projects` points into it
    MacroSources sources;
    /// Files that call macros another file defines were left as they are.
    bool lacks_macros{false};
    const names::Project project;
    std::mutex mutex; ///< for what follows, which remembers
    names::Resolver resolver{project};
    /// For what is shown at one place; see callees().
    names::Resolver display{project, names::Resolver::For::Display};
    /// For where a name leads; see declaration_of().
    names::Resolver definition{project, names::Resolver::For::Definition};
};
