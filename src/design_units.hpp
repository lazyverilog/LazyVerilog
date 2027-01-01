#pragma once

#include "analyzer.hpp"

#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

/// The module, interface, program or package a name means where one file writes it, with
/// what it declares.  Every feature that needs the ports or parameters of a unit asks
/// here; none looks for the name in the index itself.
///
/// Of several that have the name, names::nearest_units() decides, as for go-to-definition.
/// The resolver itself is not asked: it reads the names of the whole project again after
/// an edit, and hints and lint ask at every edit.  This costs the files that have the name.
/// What only the resolver knows is that a header is of the projects of what `include`s it:
/// here it is of those that list it.
class DesignUnits {
  public:
    struct File {
        std::shared_ptr<const SyntaxIndex> index;
        std::string uri;       ///< as the editor has it, when it is open
        std::string canonical; ///< without symlinks: as the index has it

        /// The file that writes what @p id says: this one, or one it `include`s.
        std::string written_in(SourceFileID id) const;
    };
    struct Unit : File { ///< of the file that declares it
        const ModuleEntry* module{nullptr};
    };

    /// As @p state's file has them.  Costs nothing until the first find().
    DesignUnits(const Analyzer& analyzer, std::shared_ptr<const DocumentState> state);

    /// Null when nothing the project has declares @p name.  What it points to lives as
    /// long as this does.
    const Unit* find(const std::string& name);
    /// The same for a name that @p file writes, a part of the design this file is of:
    /// when that is of several projects, or of none, it is read as one of this file's.
    const Unit* find(const std::string& name, const File& file);

    /// Every declaration of @p name this file can mean, for a feature that must not guess
    /// between them: those of other projects only when there is no other.  @c module is
    /// null where only a branch that is not taken has one.  Empty when none is taken.
    std::vector<Unit> declarations(const std::string& name);

    /// The files of the design, each once: the open ones, headers, the others, by path.
    /// All there are but those of other projects only.
    std::vector<File> files();

  private:
    void gather();
    std::optional<Unit> look_up(const std::string& name);
    std::optional<Unit> nearest(const std::string& name, const std::string& here);
    std::span<const ProjectIndexModuleRef> published(const std::string& name) const;
    std::vector<std::string_view> projects_of(const std::string& canonical) const;

    const Analyzer& analyzer_;
    std::shared_ptr<const DocumentState> state_;
    std::string here_; ///< the canonical uri of its file
    /// The open files by canonical uri, and what is published of the rest.
    std::map<std::string, std::shared_ptr<const DocumentState>> open_;
    std::shared_ptr<const ProjectIndexSnapshot> project_; ///< once one was asked for
    std::shared_ptr<const ProjectParseInputs> inputs_;
    std::unordered_map<std::string, std::optional<Unit>> found_;
    std::map<std::pair<std::string, std::string>, std::optional<Unit>> found_in_; ///< file, name
};
