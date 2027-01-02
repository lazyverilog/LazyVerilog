#pragma once

#include "document_state.hpp"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/// The buffers that are open, by URI, and what is known of each beside its snapshot:
/// its version, whether it was edited, whether its parse threw, whether its edit is
/// still to be announced, and the compiler's diagnostics for it.
///
/// It has no lock and no thread: Analyzer::map_mutex_ is held for every call.  Reads
/// like the map it holds, but only its own functions change that.
class OpenDocuments {
  public:
    using Map = std::unordered_map<std::string, std::shared_ptr<const DocumentState>>;

    Map::const_iterator begin() const { return docs_.begin(); }
    Map::const_iterator end() const { return docs_.end(); }
    Map::const_iterator find(const std::string& uri) const { return docs_.find(uri); }
    const std::shared_ptr<const DocumentState>& at(const std::string& uri) const {
        return docs_.at(uri);
    }
    bool contains(const std::string& uri) const { return docs_.contains(uri); }
    size_t size() const { return docs_.size(); }

    /// @p uri has a parsed snapshot, by a synchronous open or change or by the commit
    /// of a parse.
    void set_parsed(const std::string& uri, std::shared_ptr<const DocumentState> state);
    /// @p uri has a text that is still to be parsed, of version `state->doc_version`:
    /// what the compiler said of the text before is dropped.
    void set_unparsed(const std::string& uri, std::shared_ptr<const DocumentState> state);
    /// Drops @p uri and all that is known of it but its announcement, which
    /// drop_announcement() does, and its `include`s; see note_includes().  Returns
    /// whether it ever had another text than @p on_disk, what its file holds now.  One
    /// nobody edited can: the client converts a file that is not UTF-8.
    bool close(const std::string& uri, const std::optional<std::string>& on_disk);
    /// The text of @p uri has changed since it was opened; set_unparsed() sees that
    /// for itself.
    void mark_edited(const std::string& uri) { edited_.insert(uri); }

    /// Of the last set_unparsed(); nothing for a buffer that never had one, as those
    /// of the command line.
    std::optional<uint64_t> version(const std::string& uri) const;
    /// The parse of @p version threw.
    void set_parse_failed(const std::string& uri, uint64_t version) { failed_[uri] = version; }
    /// Whether that is the version the buffer has now.
    bool parse_failed(const std::string& uri) const;

    /// The buffers of which an edit has its first parse here and the parse
    /// worker has still to do what follows from it.  Whoever commits that parse puts
    /// them in; the worker takes them out, so whoever else parsed queues the buffer
    /// for it.
    void set_unannounced(const std::string& uri) { unannounced_.insert(uri); }
    bool unannounced(const std::string& uri) const { return unannounced_.contains(uri); }
    bool any_unannounced() const { return !unannounced_.empty(); }
    /// Returns whether it was one.
    bool drop_announcement(const std::string& uri) { return unannounced_.erase(uri) > 0; }

    /// Whether the `include` list of @p uri differs from the one it had when this was
    /// last asked; a closed buffer has none.
    [[nodiscard]] bool note_includes(const std::string& uri);

    /// What the compiler said, of any file; @p snapshot_versions has the versions of
    /// the open buffers it read.
    void set_semantic_diagnostics(
        std::unordered_map<std::string, std::vector<ParseDiagInfo>>&& diagnostics,
        const std::unordered_map<std::string, uint64_t>& snapshot_versions);
    void clear_semantic_diagnostics(const std::string& uri) { semantic_diagnostics_.erase(uri); }
    void clear_semantic_diagnostics() { semantic_diagnostics_.clear(); }
    std::vector<ParseDiagInfo> semantic_diagnostics(const std::string& uri) const;
    std::vector<std::string> semantic_diagnostic_uris() const;

  private:
    struct VersionedSemanticDiags {
        uint64_t version{0};
        std::vector<ParseDiagInfo> diags;
    };

    Map docs_;
    std::unordered_map<std::string, uint64_t> latest_version_;
    std::unordered_map<std::string, uint64_t> failed_;
    std::unordered_set<std::string> edited_;
    std::unordered_set<std::string> unannounced_;
    std::unordered_map<std::string, std::vector<std::string>> includes_;
    std::unordered_map<std::string, VersionedSemanticDiags> semantic_diagnostics_;
};
