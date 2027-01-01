#pragma once
#include "../config.hpp"
#include "../document_state.hpp"
#include "syntax_edit.hpp"
#include <optional>
#include <string>
#include <vector>

/// A module's header with the ports its body declares, or why it gets none.
struct AutoargEdit {
    std::string module_name;
    std::string refusal; ///< when there is no edit
    syntax_edit::Edit edit;
};

/// Of the innermost module at a place of the document.  Nullopt when that has no
/// port list to write: it declares no port in its body, or lists them already.
std::optional<AutoargEdit> autoarg_at(const DocumentState& state, int line, int col,
                                      const FormatOptions& format);

/// Of every module of the file that can have one.
std::vector<syntax_edit::Edit> autoarg_all_modules(const DocumentState& state,
                                                   const FormatOptions& format);
