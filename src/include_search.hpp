#pragma once

#include "include_resolution.hpp"
#include "parse_inputs.hpp"
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

/// Slang's header search without a parse, memoized on what decides it.  A design
/// includes a handful of distinct spellings from a handful of distinct
/// directories, so this collapses to a few stats for many files rather than one
/// search per directive per file.  Can be asked from several threads.
///
/// Mirrors SourceManager::readHeader(): an absolute spelling is taken as
/// written; a system include searches only system directories, of which the
/// parse path configures none, so it resolves to nothing; everything else
/// tries the including file's own directory and then the configured include
/// directories in order.
class IncludeSearch {
  public:
    explicit IncludeSearch(std::shared_ptr<const ProjectParseInputs> inputs)
        : inputs_(std::move(inputs)) {}

    /// The URI of the file that @p include, whose `resolved_uri` is not looked at,
    /// finds now; empty if none.
    std::string find(const IncludeResolution& include);

  private:
    const std::shared_ptr<const ProjectParseInputs> inputs_;
    // Two memos, not one.  The include directories are searched identically for
    // every file, so their answer depends only on the spelling -- folding them
    // into a key that also carries the including directory recomputes the whole
    // ordered walk once per directory that spells the same header.  On a design
    // with a few dozen include directories that is the dominant cost of the
    // check.  Split, it is one stat per (directory, spelling) plus one walk per
    // distinct spelling.
    //
    // Both are read and written from every thread.  A hit is a hash lookup and a
    // miss is one stat, so a single mutex over both costs less than per-thread
    // memos would.
    std::mutex mutex_;
    std::unordered_map<std::string, std::string> by_include_dir_;
    std::unordered_map<std::string, std::string> by_directory_;
};
