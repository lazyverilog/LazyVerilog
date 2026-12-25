#pragma once
// Code action: register an unknown macro's formatter role in lazyverilog.toml.
//
// The formatter never reads `define bodies (its output is a function of the
// file and the config alone, as clang-format's is); it must guess what a macro
// with no `[format.macros]` role expands to.  The index keeps every body, so
// the LSP can propose the config line instead.  See docs/formatter/macros.md.
#include "../analyzer.hpp"
#include "../config.hpp"
#include "../document_state.hpp"
#include "LibLsp/lsp/lsCodeAction.h"
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

/// The `[format.macros]` role a `` `define `` body maps to, or nullopt when it
/// maps to none:
/// - a statement or block (starts with `begin`, `if`, `for`, `case`, `fork`, ...
///   and ends with `;` or its closing keyword): `statement_like`;
/// - otherwise ends with `;`: `statement_terminator_like`;
/// - a complete expression with no `;`: `object_like_expr`, or
///   `function_like_expr` for a macro with formal arguments.
/// - a body that is exactly another macro's usage (`` `X `` or `` `X(...) ``,
///   nothing after it): that macro's role in @p macros (built-ins included),
///   or none when it has none -- an expression role on a wrapper of
///   `` `uvm_info `` would join the next statement onto it.  A usage with more
///   code after it (`` `ASSERT_EXPR(x); ``) is classified like any body.
/// Comments and line continuations in @p body are ignored.
std::optional<std::string_view> macro_role_for_body(std::string_view body, bool function_like,
                                                    const MacroOptions& macros = {});

/// The role @p macros lists @p name (with or without its backtick) under, or
/// nullopt; `whitespace_sensitive` is a flag, not a role.
std::optional<std::string_view> macro_configured_role(const MacroOptions& macros,
                                                      std::string_view name);

/// Whether @p name (with or without its backtick) is listed in any
/// `[format.macros]` role of @p macros, built-ins included, or flagged
/// `whitespace_sensitive`.
bool macro_role_configured(const MacroOptions& macros, std::string_view name);

/// Text to insert at a byte offset of a lazyverilog.toml.
struct MacroTomlInsertion {
    size_t offset{0};
    std::string text;
};

/// The insertion that lists @p name under `[format.macros].<role>` in @p toml,
/// keeping everything else as written: appended to the role's array, a new key
/// right under an existing `[format.macros]` header, or a new section at the
/// end.  Nullopt when @p toml does not parse, or when it does not parse to the
/// name in the role afterwards (the table written as dotted keys or inline).
std::optional<MacroTomlInsertion> macro_role_toml_insertion(std::string_view toml,
                                                            std::string_view role,
                                                            std::string_view name);

/// "Register NAME as ROLE in lazyverilog.toml" for the macro usage at
/// (@p line, @p col) of @p state, or nullopt.  Offered only when the
/// lazyverilog.toml that governs the file exists, the macro has no role in
/// @p config, and every definition the file or its project has maps to one
/// and the same role.
std::optional<CodeAction> macro_role_code_action(const Analyzer& analyzer, const Config& config,
                                                 const DocumentState& state,
                                                 const std::string& uri, int line, int col);
