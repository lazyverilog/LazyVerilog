#pragma once
#include "../analyzer.hpp"
#include "../config.hpp"
#include <cstddef>
#include <optional>
#include <string>

/// The call at a position with an argument for every formal.  Offsets are bytes
/// of the text.
struct AutoFuncCall {
    std::string name; ///< of what it calls
    /// Why it cannot be written so, as something in it would be lost; the rest
    /// is not set then.
    std::string refusal;
    /// What `text` replaces: from the name to the `)`.  What follows the call
    /// stays; `text` ends in a `;` only where the statement lacks one.
    size_t begin{0};
    size_t end{0};
    std::string text;
    /// The statement or declaration the call is in, without the statements in
    /// that: the `if (...)` of a condition.
    size_t item_begin{0};
    size_t item_end{0};
};

/// Nothing when no call has its name at (@p line, @p col), an LSP position, or
/// when nobody knows the function.
/// @p call: the `[format.function_call]` options of the file; the generated
/// call breaks where its `layout` does.
std::optional<AutoFuncCall> autofunc(const Analyzer& analyzer,
                                     const std::shared_ptr<const DocumentState>& state, int line,
                                     int col, const AutoFuncOptions& options,
                                     const FunctionOptions& call = {});
