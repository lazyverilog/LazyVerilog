#pragma once
#include "document_state.hpp"
#include "config.hpp"
#include <vector>

class DesignUnits;

/// Run all enabled lint rules against state.
/// Returns ParseDiagInfo items merged with parse diagnostics by the caller.
/// @p units: where the modules of other files come from; null: they are not checked.
std::vector<ParseDiagInfo> run_lint(const DocumentState& state, const LintConfig& config,
                                    DesignUnits* units = nullptr);
