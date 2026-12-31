#pragma once
#include "../document_state.hpp"
#include "../syntax_index.hpp"
#include "../config.hpp"
#include <string>
#include <vector>

class DesignUnits;

/// @p units: where the ports of the instantiated modules come from.
std::string autowire_apply(const DocumentState& state, DesignUnits& units,
                           const AutowireOptions& options, int target_line = -1);

std::vector<std::string> autowire_preview(const DocumentState& state, DesignUnits& units,
                                          const AutowireOptions& options, int target_line = -1);
