#include "shard_store.hpp"

#include <algorithm>

std::vector<const StoredShard*> ShardStore::sorted_by_path(const Map& shards) {
    std::vector<const StoredShard*> sorted;
    sorted.reserve(shards.size());
    for (const auto& [key, shard] : shards)
        sorted.push_back(&shard);
    std::sort(sorted.begin(), sorted.end(), [](const StoredShard* a, const StoredShard* b) {
        return a->path < b->path;
    });
    return sorted;
}

bool ShardStore::note_replaced(const std::string& uri, const StoredShard* previous,
                               const StoredShard& next, bool header) {
    // Same path, a shard before and after: the shard keeps its slot, and the
    // next publish patches just that slot.  Anything else moves slots.
    if (previous && previous->index && next.index && previous->path == next.path)
        changes_.replaced.emplace(uri, header);
    else if ((previous && previous->index) || next.index)
        changes_.layout = true;
    return !(previous && previous->index) && next.index;
}

bool ShardStore::put_header(const std::string& uri, StoredShard shard) {
    const auto previous = headers_.find(uri);
    // The same reading as the file's own shard: one of them is enough.
    if (const auto own = files_.find(uri);
        shard.own_reading && own != files_.end() && own->second.own_reading) {
        if (previous != headers_.end()) {
            headers_.erase(previous);
            changes_.layout = true;
        }
        return false;
    }
    const bool first = note_replaced(
        uri, previous != headers_.end() ? &previous->second : nullptr, shard, /*header=*/true);
    headers_[uri] = std::move(shard);
    return first;
}

bool ShardStore::put_file(const std::string& uri, StoredShard shard) {
    // A shard rebuilt with the includes it had changes no includer.
    const auto previous = files_.find(uri);
    const bool same_includes = previous != files_.end() && previous->second.index && shard.index &&
                               previous->second.index->include_dependencies ==
                                   shard.index->include_dependencies;
    const auto generation = include_graph_generation_;
    const bool first = note_replaced(uri, previous != files_.end() ? &previous->second : nullptr,
                                     shard, /*header=*/false);
    // The erase is half of a replacement, which the line above already judged.
    const bool layout = changes_.layout;
    erase_file(uri);
    changes_.layout = layout;
    if (same_includes)
        include_graph_generation_ = generation;
    if (shard.index) {
        if (!same_includes && !shard.index->include_dependencies.empty())
            ++include_graph_generation_;
        for (const auto& dependency : shard.index->include_dependencies)
            includers_[dependency].insert(uri);
    }
    // As in put_header(), whichever comes last.
    if (const auto header = headers_.find(uri);
        shard.own_reading && header != headers_.end() && header->second.own_reading) {
        headers_.erase(header);
        changes_.layout = true;
    }
    files_[uri] = std::move(shard);
    return first;
}

void ShardStore::erase_file(const std::string& uri) {
    const auto it = files_.find(uri);
    if (it == files_.end())
        return;
    if (it->second.index) {
        if (!it->second.index->include_dependencies.empty())
            ++include_graph_generation_;
        for (const auto& dependency : it->second.index->include_dependencies) {
            const auto includers = includers_.find(dependency);
            if (includers == includers_.end())
                continue;
            includers->second.erase(uri);
            if (includers->second.empty())
                includers_.erase(includers);
        }
    }
    if (it->second.index)
        changes_.layout = true;
    files_.erase(it);
}

void ShardStore::clear_files() {
    ++include_graph_generation_;
    files_.clear();
    changes_.layout = true;
    includers_.clear();
}

void ShardStore::clear_headers() {
    headers_.clear();
    changes_.layout = true;
    claims_.clear();
    standalone_.clear();
    own_parses_.clear();
}

const std::unordered_set<std::string>* ShardStore::includers(const std::string& uri) const {
    const auto it = includers_.find(uri);
    return it == includers_.end() ? nullptr : &it->second;
}

std::optional<bool> ShardStore::own_parse_stands_alone(const std::string& uri,
                                                       uint64_t generation) const {
    const auto it = own_parses_.find(uri);
    if (it == own_parses_.end() || it->second.first != generation)
        return std::nullopt;
    return it->second.second;
}

void ShardStore::reclaim_header(const std::string& uri) {
    claims_.erase(uri);
    standalone_.erase(uri);
}

bool ShardStore::forget_as_header(const std::string& uri) {
    claims_.erase(uri);
    standalone_.erase(uri);
    own_parses_.erase(uri);
    if (headers_.erase(uri) == 0)
        return false;
    changes_.layout = true;
    return true;
}

ShardStore::ReadAgain ShardStore::read_as_header_again(const std::string& uri) {
    ReadAgain again;
    again.dropped = forget_as_header(uri);
    const auto includers = includers_.find(uri);
    if (includers == includers_.end())
        return again;
    // By lookup rather than by walking every shard's dependency list, which
    // cost a full pass over the project per changed header.
    std::unordered_set<std::string> read_with_it;
    for (const auto& includer_uri : includers->second) {
        const auto entry = files_.find(includer_uri);
        if (entry == files_.end() || !entry->second.index)
            continue;
        again.paths.push_back(entry->second.path);
        read_with_it.insert(entry->second.index->include_dependencies.begin(),
                            entry->second.index->include_dependencies.end());
    }
    // What the same trees gave of other headers: a fragment has its macros from
    // them, and a header that takes this one itself may read differently now.
    const auto takes_it = [&](const std::string& other) {
        const auto shard = headers_.find(other);
        return includers->second.contains(other) ||
               (shard != headers_.end() && shard->second.index &&
                std::ranges::count(shard->second.index->include_dependencies, uri) > 0);
    };
    for (const auto& other : read_with_it)
        if (!standalone_.contains(other) || takes_it(other))
            again.dropped |= forget_as_header(other);
    return again;
}
