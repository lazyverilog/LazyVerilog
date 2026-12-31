#pragma once

#include "../analyzer.hpp"

#include <optional>
#include <string>
#include <vector>

struct RtlTreeNode {
    std::string name;
    std::string inst;
    std::string file;
    // Where the module is declared, for the client to jump to: `line` is
    // 1-based and 0 when unknown, `col` is 0-based, as in ModuleEntry.
    int line{0};
    int col{0};
    std::vector<RtlTreeNode> children;
    bool recursive{false};
    bool truncated{false};
};

/// The hierarchy below the first module of the open file at @p uri.
std::optional<RtlTreeNode> provide_rtl_tree(const Analyzer& analyzer, const std::string& uri);

/// What instantiates the first module of the open file at @p uri, up to the top.
std::optional<RtlTreeNode> provide_rtl_tree_reverse(const Analyzer& analyzer,
                                                    const std::string& uri);
