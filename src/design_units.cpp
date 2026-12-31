#include "design_units.hpp"

#include "dynamic_file_index.hpp"
#include "name_resolver.hpp"
#include "string_utils.hpp"

#include <algorithm>
#include <iterator>
#include <span>
#include <unordered_set>

namespace {

/// Of an open file; its index lives in its state.
DesignUnits::File open_file(const std::shared_ptr<const DocumentState>& state,
                            std::string canonical) {
    return {{state, &get_structural_index(*state)}, state->uri, std::move(canonical)};
}

std::optional<DesignUnits::Unit> declared_in(DesignUnits::File file, const std::string& name) {
    const auto it = file.index->module_by_name.find(name);
    if (it == file.index->module_by_name.end())
        return std::nullopt;
    const auto* module = &file.index->modules[it->second];
    return DesignUnits::Unit{std::move(file), module};
}

} // namespace

DesignUnits::DesignUnits(const Analyzer& analyzer, std::shared_ptr<const DocumentState> state)
    : analyzer_(analyzer), state_(std::move(state)),
      here_(uri_from_path(state_->normalized_path)) {}

const DesignUnits::Unit* DesignUnits::find(const std::string& name) {
    const auto [it, added] = found_.try_emplace(name);
    if (added)
        it->second = look_up(name);
    return it->second ? &*it->second : nullptr;
}

const DesignUnits::Unit* DesignUnits::find(const std::string& name, const File& file) {
    if (file.canonical == here_)
        return find(name);
    const auto [it, added] = found_in_.try_emplace({file.canonical, name});
    if (added && !(it->second = declared_in(file, name)))
        it->second = nearest(name, file.canonical);
    return it->second ? &*it->second : nullptr;
}

std::optional<DesignUnits::Unit> DesignUnits::look_up(const std::string& name) {
    // What the file declares itself comes before all others.
    if (auto own = declared_in(open_file(state_, here_), name))
        return own;
    return nearest(name, here_);
}

void DesignUnits::gather() {
    if (project_)
        return;
    project_ = analyzer_.project_index_snapshot();
    inputs_ = analyzer_.parse_inputs();
    open_.emplace(here_, state_);
    analyzer_.for_each_state([&](const auto&, const auto& state) {
        // While an edit is read there is no tree yet: the text before it has one.
        const auto& parsed = !state || state->tree ? state : state->previous_parsed;
        if (parsed && parsed->tree)
            open_.try_emplace(uri_from_path(parsed->normalized_path), parsed);
    });
}

std::vector<DesignUnits::File> DesignUnits::files() {
    gather();
    const auto own = inputs_->projects_listing(here_);
    const auto of_the_design = [&](const std::string& canonical) {
        const auto listing = inputs_->projects_listing(canonical);
        return own.empty() || listing.empty() ||
               std::ranges::find_first_of(own, listing) != own.end();
    };
    std::vector<File> all;
    for (const auto& [uri, state] : open_)
        if (of_the_design(uri))
            all.push_back(open_file(state, uri));
    std::unordered_set<std::string> seen;
    for (const auto& shard : project_->shards)
        if (auto uri = uri_from_path(shard.path);
            !open_.contains(uri) && of_the_design(uri) && seen.insert(uri).second)
            all.push_back({shard.index, uri, uri});
    return all;
}

std::vector<std::string_view> DesignUnits::projects_of(const std::string& canonical) const {
    const auto own = inputs_->projects_listing(here_);
    const auto listing = inputs_->projects_listing(canonical);
    std::vector<std::string_view> found;
    std::ranges::set_intersection(own, listing, std::back_inserter(found));
    if (found.empty())
        std::ranges::copy(listing.empty() ? own : listing, std::back_inserter(found));
    return found;
}

std::optional<DesignUnits::Unit> DesignUnits::nearest(const std::string& name,
                                                      const std::string& here) {
    gather();
    std::vector<Unit> units;
    std::vector<names::File> files; // that declare them
    const auto add = [&](Unit unit, bool unlisted) {
        const auto projects = inputs_->projects_listing(unit.canonical);
        files.push_back({.uri = unit.canonical,
                         .graph = nullptr,
                         .projects = {projects.begin(), projects.end()},
                         .unlisted = unlisted});
        units.push_back(std::move(unit));
    };
    // The first of equals is taken: as in the resolver the open ones, then headers.
    for (const auto& [uri, state] : open_)
        if (auto unit = declared_in(open_file(state, uri), name))
            add(std::move(*unit), !project_->has_file(state->normalized_path));
    std::span<const ProjectIndexModuleRef> published;
    if (const auto it = project_->module_duplicates.find(name);
        it != project_->module_duplicates.end())
        published = it->second;
    else if (const auto one = project_->module_by_name.find(name);
             one != project_->module_by_name.end())
        published = {&one->second, 1};
    for (const auto& ref : published) {
        auto uri = uri_from_path(project_->module_path(ref));
        if (open_.contains(uri)) // what is open says it itself
            continue;
        add({{ref.shard, uri, uri}, &ref.shard->modules[ref.module_index]}, false);
    }
    if (units.empty())
        return std::nullopt;

    std::vector<const names::File*> declaring;
    for (const auto& file : files)
        declaring.push_back(&file);
    const names::File asking{.uri = here, .graph = nullptr, .projects = projects_of(here)};
    return std::move(units[names::nearest_units(asking, declaring, std::nullopt).front()]);
}
