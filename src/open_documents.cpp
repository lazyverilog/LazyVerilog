#include "open_documents.hpp"

#include <utility>

void OpenDocuments::set_parsed(const std::string& uri, std::shared_ptr<const DocumentState> state) {
    docs_[uri] = std::move(state);
}

void OpenDocuments::set_unparsed(const std::string& uri,
                                 std::shared_ptr<const DocumentState> state) {
    if (const auto doc = docs_.find(uri);
        doc != docs_.end() && doc->second && doc->second->text != state->text)
        edited_.insert(uri);
    latest_version_[uri] = state->doc_version;
    docs_[uri] = std::move(state);
    semantic_diagnostics_.erase(uri);
}

bool OpenDocuments::close(const std::string& uri, const std::optional<std::string>& on_disk) {
    const auto doc = docs_.find(uri);
    const bool differs = doc != docs_.end() && doc->second && doc->second->text != on_disk;
    docs_.erase(uri);
    latest_version_.erase(uri);
    failed_.erase(uri);
    semantic_diagnostics_.erase(uri);
    return edited_.erase(uri) > 0 || differs;
}

std::optional<uint64_t> OpenDocuments::version(const std::string& uri) const {
    const auto it = latest_version_.find(uri);
    if (it == latest_version_.end())
        return std::nullopt;
    return it->second;
}

bool OpenDocuments::parse_failed(const std::string& uri) const {
    const auto failed = failed_.find(uri);
    return failed != failed_.end() && version(uri) == failed->second;
}

bool OpenDocuments::note_includes(const std::string& uri) {
    const auto doc = docs_.find(uri);
    if (doc == docs_.end() || !doc->second)
        return includes_.erase(uri) > 0;
    auto& known = includes_[uri];
    if (known == doc->second->include_dependencies)
        return false;
    known = doc->second->include_dependencies;
    return true;
}

void OpenDocuments::set_semantic_diagnostics(
    std::unordered_map<std::string, std::vector<ParseDiagInfo>>&& diagnostics,
    const std::unordered_map<std::string, uint64_t>& snapshot_versions) {
    for (auto& [uri, diags] : diagnostics) {
        // Check version only for open buffers that have a tracked version.
        // Closed/filelist-only files have no entry in latest_version_ and
        // no entry in snapshot_versions — commit their diagnostics unconditionally.
        const auto snapshot = snapshot_versions.find(uri);
        const auto current = version(uri);
        if (snapshot != snapshot_versions.end() && current && snapshot->second != *current)
            continue; // open buffer was edited since snapshot — stale
        semantic_diagnostics_[uri] = VersionedSemanticDiags{
            .version = current.value_or(0),
            .diags = std::move(diags),
        };
    }
}

std::vector<ParseDiagInfo> OpenDocuments::semantic_diagnostics(const std::string& uri) const {
    const auto it = semantic_diagnostics_.find(uri);
    if (it == semantic_diagnostics_.end())
        return {};
    // Mirror set_semantic_diagnostics(): only open buffers are version-tracked.
    // Closed/filelist-only files (and files opened via the synchronous CLI
    // Analyzer::open() path, which does not register a version) have no
    // latest_version_ entry — publish their diagnostics unconditionally rather
    // than treating "untracked" the same as "stale".
    const auto current = version(uri);
    if (current && it->second.version != *current)
        return {}; // stale cache entry — don't publish
    return it->second.diags;
}

std::vector<std::string> OpenDocuments::semantic_diagnostic_uris() const {
    std::vector<std::string> uris;
    uris.reserve(semantic_diagnostics_.size());
    for (const auto& [uri, _] : semantic_diagnostics_)
        uris.push_back(uri);
    return uris;
}
