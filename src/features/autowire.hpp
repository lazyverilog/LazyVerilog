#pragma once
#include "../config.hpp"
#include "../document_state.hpp"
#include "syntax_edit.hpp"
#include <optional>
#include <string>
#include <vector>

class DesignUnits;

/// Declares the signals that the module at @p target_line (the first one when
/// negative) drives but does not declare.  Nullopt when there are none.
/// @p units: where the ports of the instantiated modules come from.
std::optional<syntax_edit::Edit> autowire_edit(const DocumentState& state, DesignUnits& units,
                                               const AutowireOptions& options,
                                               int target_line = -1);

std::vector<std::string> autowire_preview(const DocumentState& state, DesignUnits& units,
                                          const AutowireOptions& options, int target_line = -1);
