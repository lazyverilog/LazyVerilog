#pragma once
#include "../document_state.hpp"
#include "../syntax_index.hpp"
#include "../config.hpp"
#include <map>
#include <optional>
#include <string>
#include <vector>

class DesignUnits;

struct AutoinstResult {
    std::string module_name;
    // Verbatim `#(...)` override written on the existing instance, empty when
    // there is none.  AutoInst rewrites the port list; deleting the parameter
    // section would silently change the instantiated design.
    std::string parameter_text;
    std::string instance_name;
    std::vector<std::string> port_names;
    std::map<std::string, std::string> existing_connections;
    int line_start{0};
    int line_end{0};
};

/// Of the instance at @p line, the ports of the module it is one of.
std::optional<AutoinstResult> autoinst_impl(const DocumentState& state, int line, int col,
                                            DesignUnits& units);

std::string format_autoinst(const AutoinstResult& result, const std::string& source);
