#pragma once

// Formatting a file with conditional directives one branch selection at a
// time.  See docs/superpowers/specs/2026-12-20-formatter-branch-runs-design.md.

#include "formatter_renderer.hpp"

namespace svfmt {

// Every formatting caller enters here: format_source() and the test
// harnesses, so they all test what a user gets.
inline void format_tokens(TokenStream& tokens, const FormatOptions& opts) {
    run_format_passes(tokens, opts);
}

} // namespace svfmt
