#pragma once
#include "../config.hpp"
#include "../document_state.hpp"
#include "syntax_edit.hpp"
#include <optional>
#include <string>
#include <vector>

class DesignUnits;

struct AutowireResult {
    syntax_edit::Edit edit;
    std::vector<std::string> preview; ///< what the edit adds, to ask the user
};

/// Declares the signals that the module at @p target_line (the first one when
/// negative) drives but does not declare.  Nullopt when there are none.
/// @p units: where the ports of the instantiated modules come from.
/// Throws syntax_edit::Refusal when there is no place to declare them, so a
/// preview is only shown of what can be done.
std::optional<AutowireResult> autowire(const DocumentState& state, DesignUnits& units,
                                       const AutowireOptions& options, int target_line = -1);
