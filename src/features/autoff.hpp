#pragma once
#include "../document_state.hpp"
#include "syntax_edit.hpp"
#include <string>
#include <vector>

struct AutoffPair {
    std::string src;
    std::string dst;
    bool missing_if{false};
    bool missing_else{false};
};

/// The registers that lack an assignment, and the edits that add those: one
/// plan, which the preview shows and the command applies.
struct AutoffResult {
    std::vector<AutoffPair> pairs;
    std::vector<syntax_edit::Edit> edits;
    std::string error;
    bool warn{false};
    bool has_error{false};
};

/// For the declaration on @p cursor_line.
AutoffResult autoff(const DocumentState& state, int cursor_line,
                    const std::string& register_pattern);

/// For every two-signal declaration of the file.
AutoffResult autoff_all(const DocumentState& state, const std::string& register_pattern);
