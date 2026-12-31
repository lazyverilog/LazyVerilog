#pragma once

#include "analyzer.hpp"

#include <map>
#include <memory>
#include <optional>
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
    struct Unit {
        const ModuleEntry* module{nullptr};
        std::shared_ptr<const SyntaxIndex> index; ///< of the file that declares it
        std::string uri;                          ///< of that file
    };

    /// As @p state's file has them.  Costs nothing until the first find().
    DesignUnits(const Analyzer& analyzer, std::shared_ptr<const DocumentState> state);

    /// Null when nothing the project has declares @p name.  What it points to lives as
    /// long as this does.
    const Unit* find(const std::string& name);

  private:
    std::optional<Unit> look_up(const std::string& name);

    const Analyzer& analyzer_;
    std::shared_ptr<const DocumentState> state_;
    /// The other open files by uri, and what is published of the rest.
    std::map<std::string, std::shared_ptr<const DocumentState>> open_;
    std::shared_ptr<const ProjectIndexSnapshot> project_; ///< once one was asked for
    std::shared_ptr<const ProjectParseInputs> inputs_;
    std::unordered_map<std::string, std::optional<Unit>> found_;
};
