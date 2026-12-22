#pragma once
#include "../document_state.hpp"
#include "../syntax_index.hpp"

#include <functional>
#include <optional>
#include <span>
#include <string>

struct OpenIndexShard;

/// AutoInst with `[autoinst].use_named_arguments = false`.
///
/// Either `text` replaces the byte range [begin, end) of the document, or
/// `refusal` says why no positional list can be written.  A positional list
/// that is wrong still compiles, so nothing is guessed: what cannot be read
/// exactly is refused.
struct AutoinstPositional {
    std::string module_name;
    std::string refusal;
    size_t begin{0};
    size_t end{0};
    std::string text; // not formatted; first line starts at `begin`
};

/// Project root of a normalized path, empty for a file in no project.
using ProjectOfPath = std::function<std::string(const std::string&)>;

/// Nullopt where the named form offers nothing either: no instance on the line,
/// or a module that is not known or has no ports.
std::optional<AutoinstPositional> autoinst_positional(const DocumentState& state, int line, int col,
                                                      std::span<const OpenIndexShard> opened_shards,
                                                      const ProjectIndexSnapshot* project_index,
                                                      const ProjectOfPath& project_of);
