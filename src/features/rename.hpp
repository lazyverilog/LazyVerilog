#pragma once
#include "LibLsp/lsp/textDocument/prepareRename.h"
#include "LibLsp/lsp/textDocument/rename.h"
#include "analyzer.hpp"

#include <stdexcept>

/// A rename the server will not do, with the reason to show the user.
struct RenameRefused : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Wait until every file is read, and throw RenameRefused when that takes too
/// long: a rename before that would miss the uses in the others.
void require_everything_read(const Analyzer& analyzer);

/// A symbol whose declaration cannot be found (a library member the server
/// never indexed) throws RenameRefused: its rename could only be partial.  So
/// does whatever provide_rename() refuses.
std::optional<PrepareRenameResult> prepare_rename(const Analyzer& analyzer,
                                                  const lsTextDocumentPositionParams& params,
                                                  bool implicit_project = false);

/// @p implicit_project: the file asking is in an implicit project, whose file
/// set nobody chose.  Renaming a module, interface or package declared more
/// than once there would rewrite every copy, so it throws RenameRefused.
///
/// Also refused: a rename that would leave a use as it is -- the one asked
/// from, one a macro writes, one in a file of @p not_indexed, or one whose
/// owner cannot be told.
lsWorkspaceEdit provide_rename(const Analyzer& analyzer, const TextDocumentRename::Params& params,
                               bool implicit_project = false,
                               const Analyzer::NotIndexed* not_indexed = nullptr);
