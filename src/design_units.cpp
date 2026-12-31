#include "design_units.hpp"

#include "dynamic_file_index.hpp"
#include "name_resolver.hpp"
#include "string_utils.hpp"

#include <algorithm>
#include <span>

DesignUnits::DesignUnits(const Analyzer& analyzer, std::shared_ptr<const DocumentState> state)
    : analyzer_(analyzer), state_(std::move(state)) {}

const DesignUnits::Unit* DesignUnits::find(const std::string& name) {
    const auto [it, added] = found_.try_emplace(name);
    if (added)
        it->second = look_up(name);
    return it->second ? &*it->second : nullptr;
}

std::optional<DesignUnits::Unit> DesignUnits::look_up(const std::string& name) {
    // Of an open file; its index lives in its state.
    const auto in_open = [&](const std::shared_ptr<const DocumentState>& state)
        -> std::optional<Unit> {
        const auto& index = get_structural_index(*state);
        const auto it = index.module_by_name.find(name);
        if (it == index.module_by_name.end())
            return std::nullopt;
        return Unit{&index.modules[it->second], {state, &index}, state->uri};
    };
    // What the file declares itself comes before all others.
    if (auto own = in_open(state_))
        return own;

    const auto here = uri_from_path(state_->normalized_path);
    if (!project_) {
        project_ = analyzer_.project_index_snapshot();
        inputs_ = analyzer_.parse_inputs();
        analyzer_.for_each_state([&](const auto&, const auto& state) {
            // While an edit is read there is no tree yet: the text before it has one.
            const auto& parsed = !state || state->tree ? state : state->previous_parsed;
            if (parsed && parsed->tree)
                if (auto uri = uri_from_path(parsed->normalized_path); uri != here)
                    open_.try_emplace(std::move(uri), parsed);
        });
    }

    std::vector<Unit> units;
    std::vector<names::File> files; // that declare them
    const auto add = [&](Unit unit, std::string uri, bool unlisted) {
        const auto projects = inputs_->projects_listing(uri);
        units.push_back(std::move(unit));
        files.push_back({.uri = std::move(uri),
                         .graph = nullptr,
                         .projects = {projects.begin(), projects.end()},
                         .unlisted = unlisted});
    };
    // The first of equals is taken: as in the resolver the open ones, then headers.
    for (const auto& [uri, state] : open_)
        if (auto unit = in_open(state))
            add(std::move(*unit), uri, !project_->has_file(state->normalized_path));
    std::span<const ProjectIndexModuleRef> published;
    if (const auto it = project_->module_duplicates.find(name);
        it != project_->module_duplicates.end())
        published = it->second;
    else if (const auto one = project_->module_by_name.find(name);
             one != project_->module_by_name.end())
        published = {&one->second, 1};
    for (const auto& ref : published) {
        auto uri = uri_from_path(project_->module_path(ref));
        if (uri == here || open_.contains(uri)) // what is open says it itself
            continue;
        add({&ref.shard->modules[ref.module_index], ref.shard, uri}, uri, false);
    }
    if (units.empty())
        return std::nullopt;

    std::vector<const names::File*> declaring;
    for (const auto& file : files)
        declaring.push_back(&file);
    const auto listing = inputs_->projects_listing(here);
    const names::File asking{
        .uri = here, .graph = nullptr, .projects = {listing.begin(), listing.end()}};
    return std::move(units[names::nearest_units(asking, declaring, std::nullopt).front()]);
}
