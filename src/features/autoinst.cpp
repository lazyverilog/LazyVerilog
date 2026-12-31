#include "autoinst.hpp"
#include "../design_units.hpp"
#include "../string_utils.hpp"
#include "../syntax_index_shared.hpp"
#include <algorithm>
#include <unordered_set>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>

using namespace slang;
using namespace slang::syntax;

// ── Collect HierarchyInstantiation candidates ─────────────────────────────────

struct InstCandidate {
    int first_line; // 0-based
    const HierarchyInstantiationSyntax* node;
};

struct InstCollector : public SyntaxVisitor<InstCollector> {
    const SourceManager& sm;
    std::vector<InstCandidate> candidates;

    explicit InstCollector(const SourceManager& s) : sm(s) {}

    void handle(const HierarchyInstantiationSyntax& node) {
        auto tok = node.getFirstToken();
        if (tok.valid() && tok.location().valid()) {
            size_t ln = sm.getFileLineNumber(tok.location());
            int line_0 = (int)(ln > 0 ? ln - 1 : 0);
            candidates.push_back({line_0, &node});
        }
        visitDefault(node);
    }
};

// ── Find end line of instantiation (scan for ';') ────────────────────────────

static int find_inst_end(const std::vector<std::string>& lines, int start_line) {
    for (int i = start_line; i < (int)lines.size(); ++i) {
        if (lines[i].find(';') != std::string::npos)
            return i;
    }
    return (int)lines.size() - 1;
}

static bool is_instance_port_direction(std::string_view direction) {
    // Module parameters are stored alongside ports in SyntaxIndex::ModuleEntry
    // so parameter-completion and signature-help can share the same compact
    // module facts.  AutoInst, however, emits the instance *port* connection
    // list and must not turn #(parameter WIDTH=...) into .WIDTH(...).
    return direction != "parameter" && direction != "localparam";
}

static void push_unique_port(std::vector<std::string>& ports, std::unordered_set<std::string>& seen,
                             std::string name) {
    if (!name.empty() && seen.insert(name).second)
        ports.push_back(std::move(name));
}

static std::vector<std::string> port_names_of(const ModuleEntry& module) {
    std::vector<std::string> names;
    for (const auto& port : module.ports)
        if (is_instance_port_direction(port.direction))
            names.push_back(port.name);
    return names;
}

// ── Main implementation ───────────────────────────────────────────────────────

std::optional<AutoinstResult> autoinst_impl(const DocumentState& state, int line, int /*col*/,
                                            DesignUnits& units) {
    if (!state.tree)
        return std::nullopt;

    auto& sm = state.tree->sourceManager();
    InstCollector collector(sm);
    state.tree->root().visit(collector);

    auto& candidates = collector.candidates;
    if (candidates.empty())
        return std::nullopt;

    // Sort descending by first_line
    std::sort(
        candidates.begin(), candidates.end(),
        [](const InstCandidate& a, const InstCandidate& b) { return a.first_line > b.first_line; });

    auto lines = split_lines_owned(state.text);

    // Find the first candidate where target line <= end_line
    for (const auto& cand : candidates) {
        if (cand.first_line > line)
            continue;
        int end_line = find_inst_end(lines, cand.first_line);
        if (line > end_line)
            continue;

        // Found the instantiation
        const auto* node = cand.node;
        std::string module_type = std::string(node->type.valueText());

        // Get instance name
        std::string inst_name = module_type;
        for (uint32_t i = 0; i < node->instances.size(); ++i) {
            const auto* inst = node->instances[i];
            if (inst && inst->decl) {
                inst_name = std::string(inst->decl->name.valueText());
                break;
            }
        }

        const auto* unit = units.find(module_type);
        auto port_names = unit ? port_names_of(*unit->module) : std::vector<std::string>{};
        if (port_names.empty())
            return std::nullopt;

        AutoinstResult result;
        result.module_name = module_type;
        if (node->parameters)
            result.parameter_text = node->parameters->toString();
        result.instance_name = inst_name;
        result.port_names = std::move(port_names);
        result.line_start = cand.first_line;
        result.line_end = end_line;
        for (const auto* inst : node->instances) {
            if (!inst)
                continue;
            for (const auto* conn : inst->connections) {
                if (const auto* named = conn ? conn->as_if<NamedPortConnectionSyntax>() : nullptr) {
                    std::string signal = simple_identifier_from_expr(named->expr);
                    if (!signal.empty())
                        result.existing_connections[std::string(named->name.valueText())] = signal;
                }
            }
            break;
        }
        return result;
    }
    return std::nullopt;
}

// ── Format autoinst ───────────────────────────────────────────────────────────

std::string format_autoinst(const AutoinstResult& result, const std::string& source) {
    auto lines = split_lines_owned(source);

    // Detect base indent from original line
    std::string base_indent;
    if (result.line_start < (int)lines.size()) {
        const std::string& orig = lines[result.line_start];
        size_t first_non_space = orig.find_first_not_of(" \t");
        if (first_non_space != std::string::npos)
            base_indent = orig.substr(0, first_non_space);
    }
    std::string port_indent = base_indent + "    ";

    // Parse existing connections
    auto existing = result.existing_connections;

    // Find longest port name for alignment
    size_t max_name_len = 0;
    for (const auto& p : result.port_names)
        max_name_len = std::max(max_name_len, p.size());

    std::string out;
    out += base_indent + result.module_name + " ";
    if (!result.parameter_text.empty())
        out += result.parameter_text + " ";
    out += result.instance_name + " (\n";

    for (size_t i = 0; i < result.port_names.size(); ++i) {
        const auto& name = result.port_names[i];
        // Pad port name
        std::string padded = name;
        while (padded.size() < max_name_len)
            padded += ' ';
        std::string comma = (i + 1 < result.port_names.size()) ? "," : "";
        std::string conn = name; // default: connect to same-name signal
        auto it = existing.find(name);
        if (it != existing.end() && !it->second.empty())
            conn = it->second;
        out += port_indent + "." + padded + " (" + conn + ")" + comma + "\n";
    }
    out += base_indent + ");";
    return out;
}
