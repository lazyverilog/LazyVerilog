#pragma once

#include "name_resolver.hpp"
#include "parse_inputs.hpp"
#include "string_utils.hpp"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>

/// Which files can mean what one of a project declares: not those of a third.
class ProjectFilter {
  public:
    using Roots = std::set<std::string>;

    ProjectFilter(std::shared_ptr<const ProjectParseInputs> inputs, const names::Project& project)
        : inputs_(std::move(inputs)), project_(&project) {}
    /// Without name graphs: what the files of others are is for add() to say.
    explicit ProjectFilter(std::shared_ptr<const ProjectParseInputs> inputs)
        : inputs_(std::move(inputs)) {}

    /// The project whose directory @p path is in, or nothing.
    std::string home(const std::string& path) {
        const auto slash = path.find_last_of("/\\");
        const auto dir = slash == std::string::npos ? std::string{} : path.substr(0, slash);
        const auto [it, added] = by_dir_.try_emplace(dir);
        if (added && inputs_)
            it->second = inputs_->project_root_for(std::filesystem::path(path)).string();
        return it->second;
    }
    /// The projects that have the file: the one around it, and those whose
    /// filelist names it or a file that `include`s it.
    const Roots& projects_of(std::string_view uri) {
        const auto [it, added] = by_uri_.try_emplace(std::string(uri));
        auto& roots = it->second;
        if (!added)
            return roots;
        if (project_) {
            for (const auto shard : project_->shards_of(uri))
                for (const auto project : project_->file(shard).projects)
                    roots.emplace(project);
        } else if (inputs_) {
            for (const auto& project : inputs_->projects_listing(it->first))
                roots.insert(project);
        }
        const auto path = path_from_file_uri(it->first);
        if (auto root = home(path); !root.empty())
            roots.insert(std::move(root));
        return roots;
    }
    /// Says that @p uri, which the index does not have, is of @p projects too.
    void add(std::string_view uri, const Roots& projects) {
        projects_of(uri);
        by_uri_[std::string(uri)].insert(projects.begin(), projects.end());
    }
    /// Whether the file is of one of @p projects, or of none.
    bool admits(std::string_view uri, const Roots& projects) {
        const auto& own = projects_of(uri);
        return own.empty() || projects.empty() ||
               std::ranges::any_of(own, [&](const auto& root) { return projects.contains(root); });
    }

  private:
    std::shared_ptr<const ProjectParseInputs> inputs_;
    const names::Project* project_{nullptr};
    std::unordered_map<std::string, std::string> by_dir_;
    std::unordered_map<std::string, Roots> by_uri_;
};
