#pragma once
#include "../analyzer.hpp"
#include "../config.hpp"
#include "LibLsp/lsp/lsWorkspaceEdit.h"
#include <optional>
#include <string>

/// @p call: the `[format.function_call]` options of the file; the generated
/// call breaks where its `layout` does.
std::optional<lsWorkspaceEdit> autofunc(
    const Analyzer& analyzer, const std::string& uri,
    int line, int col, const AutoFuncOptions& options,
    const FunctionOptions& call = {});
