#pragma once

#include "../document_state.hpp"
#include "syntax_edit.hpp"

#include <functional>
#include <optional>
#include <span>
#include <string>

class DesignUnits;
struct OpenIndexShard;
struct ProjectIndexSnapshot;

/// AutoInst: the instance's statement with every port of the module connected,
/// or why there is none.  What is connected stays as written; nothing that
/// cannot be read exactly is guessed.
struct AutoinstEdit {
    std::string module_name;
    std::string refusal;
    syntax_edit::Edit edit; // its text is not formatted
};

inline constexpr auto kSeveralInstances = "there are several instances here, put the cursor on one";

/// With named connections.  Nullopt where there is nothing to offer: no
/// instance on the line, or a module that is not known or has no ports.
std::optional<AutoinstEdit> autoinst_named(const DocumentState& state, int line, int col,
                                           DesignUnits& units);

/// Project root of a normalized path, empty for a file in no project.
using ProjectOfPath = std::function<std::string(const std::string&)>;

/// With positional ones, `[autoinst].use_named_arguments = false`.  A positional
/// list that is wrong still compiles, so every declaration of the module has to
/// agree on its ports.
std::optional<AutoinstEdit> autoinst_positional(const DocumentState& state, int line, int col,
                                                std::span<const OpenIndexShard> opened_shards,
                                                const ProjectIndexSnapshot* project_index,
                                                const ProjectOfPath& project_of);
