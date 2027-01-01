#pragma once
#include "../analyzer.hpp"
#include "../document_state.hpp"
#include "LibLsp/lsp/lsTextDocumentPositionParams.h"
#include "LibLsp/lsp/textDocument/completion.h"
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>

/// The completion list for a cursor position.  @p design is the file's project's
/// [design] (config_for(uri)): which files are headers.
CompletionList complete(const lsTextDocumentPositionParams& params,
                        const std::shared_ptr<const DocumentState>& snapshot,
                        const Analyzer& analyzer, const DesignConfig& design);

/// The snapshot completion should answer from for @p params.
///
/// The editor sends completion right behind the didChange that typed the
/// trigger character, so `get_state()` is usually the text-only placeholder:
/// with no tree, `p_sequencer.` cannot be seen as member access and the
/// generic identifier list comes back instead.  After a `.`, `::` or `` ` ``
/// this waits up to @p budget for that parse, unless the previous parse of
/// the file took longer than the budget; plain identifier typing never waits.
/// It never answers from the one-keystroke-old fallback: completion reads the
/// cursor's surroundings out of the snapshot's own text, and the old text does
/// not have the `.` the user just typed.  See docs/dev/edit-perf.md.
std::shared_ptr<const DocumentState>
completion_document_state(const Analyzer& analyzer, const lsTextDocumentPositionParams& params,
                          std::chrono::milliseconds budget = std::chrono::milliseconds(150));

/// `include completion's directory listings (#214), cached per directory.
///
/// Drop the listing of @p dir: the parent of a path the watcher reports
/// created or deleted.  Never for a change event.
void invalidate_include_dir_listing(const std::filesystem::path& dir);
/// didOpen/didSave of @p uri, for clients that send no watcher events: drop
/// its parent's listing when that listing lacks the file.  One lookup, never a
/// directory scan; nothing is normalized while no listing is cached.
void note_include_dir_file(const std::string& uri);
/// Drop every listing: a config reload.
void invalidate_include_dir_listings();
/// Test hook: directories listed so far, cache misses only.
size_t include_dir_listing_count();
