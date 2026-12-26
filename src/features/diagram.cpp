#include "diagram.hpp"

#include "../string_utils.hpp"

#include <chrono>

namespace diagram {

namespace {

std::string region_json(const Region& region) {
    std::string json = "{\"name\":" + json_quoted(region.name);
    json += ",\"row\":" + std::to_string(region.row);
    json += ",\"endRow\":" + std::to_string(region.end_row);
    json += ",\"line\":" + std::to_string(region.line);
    json += ",\"endLine\":" + std::to_string(region.end_line);
    if (!region.def_uri.empty()) {
        json += ",\"defUri\":" + json_quoted(region.def_uri);
        json += ",\"defLine\":" + std::to_string(region.def_line);
        json += ",\"defCol\":" + std::to_string(region.def_col);
    }
    return json + "}";
}

template <typename Items, typename Fn> std::string json_array(const Items& items, Fn&& fn) {
    std::string json = "[";
    for (const auto& item : items) {
        if (json.size() > 1)
            json += ",";
        json += fn(item);
    }
    return json + "]";
}

} // namespace

std::string provide_diagram(const Analyzer& analyzer, const std::string& uri,
                            const RenderOptions& options) {
    // Not the previous parse: a picture has no way to show that it is old.
    analyzer.get_parsed_state(uri, std::chrono::milliseconds(150));
    const auto state = analyzer.get_state(uri);
    if (!state)
        return "null";
    if (!state->tree) {
        if (!analyzer.parse_failed(uri))
            return "{\"pending\":true}";
        return "{\"lines\":[\"This file could not be parsed: its code is nested too deeply.\"],"
               "\"modules\":[],\"blocks\":[]}";
    }

    // Asked first: an index published in between has what this one says is missing.
    const bool more_to_come = analyzer.files_unpublished();
    auto modules = read_modules(analyzer, *state);
    if (more_to_come)
        for (auto& module : modules)
            for (const auto& block : module.blocks)
                if (!block.resolved) {
                    module.notes.push_back(
                        "the project is still being indexed: draw again for more modules");
                    break;
                }
    const auto picture = render(modules, options);
    return "{\"lines\":" + json_array(picture.lines, [](const auto& line) {
               return json_quoted(line);
           }) + ",\"modules\":" + json_array(picture.modules, region_json) +
           ",\"blocks\":" + json_array(picture.blocks, region_json) + "}";
}

} // namespace diagram
