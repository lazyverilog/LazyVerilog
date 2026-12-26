#pragma once

#include "LibLsp/lsp/textDocument/inlayHint.h"
#include "analyzer.hpp"

#include <vector>

/// Appends a `name:` hint before each positional argument of the calls inside
/// classes that start on lines @p first_line..@p last_line of @p state (#65).
///
/// The callee comes from Analyzer::callees(); a call whose arguments do
/// not fit it, or that is still being typed, gets no hint, and neither does an
/// argument that already says what it is.  The rules are in docs/lsp/index.md.
void append_argument_hints(const Analyzer& analyzer,
                           const std::shared_ptr<const DocumentState>& state, int first_line,
                           int last_line, std::vector<lsInlayHint>& hints);
