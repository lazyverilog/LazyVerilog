#pragma once

#include "../analyzer.hpp"
#include "diagram_model.hpp"

#include <string>
#include <vector>

/// `:Diagram`: the modules of the current buffer as ASCII art.
namespace diagram {

struct RenderOptions {
    /// Columns to fit into.  Below kMinWidth the picture stays kMinWidth wide.
    int width{120};
    /// One row per wire and no shortened names, however wide that gets.
    bool full{false};
};

inline constexpr int kMinWidth = 80;

struct Region {
    std::string name;
    int row{0}; ///< 0-based, into Picture::lines
    int end_row{0};
    int line{0}; ///< 1-based, in the buffer
    int end_line{0};
    std::string def_uri; ///< of the module an instance has; empty when unknown
    int def_line{0};
    int def_col{0};
};

struct Picture {
    std::vector<std::string> lines; ///< printable ASCII only
    std::vector<Region> modules;
    std::vector<Region> blocks;
};

/// Draws @p modules.  A pure function: equal input gives equal output.
Picture render(const std::vector<Module>& modules, const RenderOptions& options);

/// The answer to `lazyverilog.diagram`: `{"lines":[..],"modules":[..],
/// "blocks":[..]}`, or `{"pending":true}` while the newest text is being
/// parsed, so that a client never shows a picture of older text.
std::string provide_diagram(const Analyzer& analyzer, const std::string& uri,
                            const RenderOptions& options);

} // namespace diagram
