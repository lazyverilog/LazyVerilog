#include "connect.hpp"
#include "../syntax_index_shared.hpp"
#include "../dynamic_file_index.hpp"
#include "../port_order.hpp"
#include "../string_utils.hpp"
#include "instance_edit.hpp"
#include "syntax_edit.hpp"

#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace {

using instance_edit::Wanted;
using slang::syntax::MemberSyntax;
using slang::syntax::ModuleDeclarationSyntax;
using syntax_edit::Document;
using syntax_edit::Refusal;

/// One file's structural view for the duration of a single Connect request.
///
/// Nothing here is owned that something else already owns for long enough.  An
/// open buffer's text and index belong to its immutable DocumentState, which
/// `state` keeps alive; a closed project file's shard belongs to the analyzer's
/// cache, which `index_owner` keeps alive.  Copying either instead -- which is
/// what this struct did -- duplicated the whole project index on every Connect
/// request, and a shard carries every name written in its file.
struct FileView {
    std::string uri;
    std::string path;
    // The index this view answers from, borrowed.  For an open buffer it is the
    // structural index cached on `state`; for a closed file it is the shard
    // `index_owner` holds.  Mirrors ExtraFileInfo::index_ref().
    std::shared_ptr<const SyntaxIndex> index_owner;
    const SyntaxIndex* index_ptr{nullptr};
    const SyntaxIndex& index_ref() const {
        static const SyntaxIndex empty{};
        return index_ptr ? *index_ptr : empty;
    }

    // Non-null only for open/current buffers.  Per project architecture, these
    // live SyntaxTree snapshots are authoritative for edit-local facts such as
    // declarations in unsaved text.  Closed/filelist files keep only SyntaxIndex.
    std::shared_ptr<const DocumentState> state;
};

struct ResolvedInst {
    std::string path;          // Hierarchical path, e.g. top.u_mid.u_leaf.
    std::string inst_name;     // Instance token at this hierarchy level.
    std::string module_name;   // Module type instantiated by inst_name.
    std::string parent_path;   // Hierarchical path of containing module instance/root.
    std::string parent_module; // Module that textually contains this instance.
    std::string file_uri;      // File that contains the instance text.
    InstanceEntry entry;
};

struct TextEdit {
    std::string uri;
    std::pair<int, int> begin; // line and LSP column
    std::pair<int, int> end;
    std::string text;
};

struct PreviewEdit {
    std::string file;
    int line{1};
    std::string description;
    bool warning{false};
};

/// One allocation and one escaper, shared with the other hand-built JSON
/// responses in server.cpp.  The copy this replaced escaped the C0 controls
/// correctly and the other one did not, which is the whole reason there is
/// now only one.
static std::string q(const std::string& s) { return json_quoted(s); }

static std::string basename_from_uri(const std::string& uri) {
    const auto pos = uri.find_last_of('/');
    return pos == std::string::npos ? uri : uri.substr(pos + 1);
}

/// A view onto an open buffer.  The structural index and the text both live on
/// the snapshot, which the view holds, so neither is copied.
static FileView open_buffer_view(std::string uri, std::string path,
                                 std::shared_ptr<const DocumentState> state) {
    FileView file;
    file.uri = std::move(uri);
    // An open buffer that is not a filelist entry has no path from the caller,
    // and the snapshot already holds its normalized one.  Leaving it empty made
    // every open buffer unrankable -- which did not matter while `files` order
    // was arbitrary, and is the whole answer now that it is not.
    file.path = path.empty() ? state->normalized_path : std::move(path);
    file.index_ptr = &get_structural_index(*state);
    file.state = std::move(state);
    return file;
}

static std::vector<FileView> collect_files(const Analyzer& analyzer, const std::string& uri) {
    std::vector<FileView> files;
    std::unordered_set<std::string> seen;
    // Once: get_state() takes the analyzer lock, and both the defensive push
    // below and the ordering at the end need this same snapshot.
    const auto asking_state = analyzer.get_state(uri);

    // Open buffers are authoritative: they contain unsaved edits.  Derive the
    // structural view from the live SyntaxTree on demand instead of relying on
    // a didChange-built current-file index.
    analyzer.for_each_state([&](const std::string& state_uri,
                                const std::shared_ptr<const DocumentState>& state) {
        if (!state || !seen.insert(state_uri).second)
            return;
        files.push_back(open_buffer_view(state_uri, {}, state));
    });

    // Filelist entries fill in library modules / sibling modules. If an extra
    // file is also open, skip it so the open-buffer version wins.  Closed files
    // answer from their shard; Editor parses the few that receive edits.
    // Held in a local: a range-for over `*ptr()` drops the temporary shared_ptr
    // before the loop body runs (C++20), leaving the vector owned only by the
    // analyzer's cache, which a parse worker may reset mid-loop.
    const auto extra_files = analyzer.extra_file_snapshot_ptr();
    for (const auto& extra : *extra_files) {
        if (!seen.insert(extra.uri).second)
            continue;
        if (extra.state) {
            files.push_back(open_buffer_view(extra.uri, extra.path, extra.state));
        } else {
            FileView file;
            file.uri = extra.uri;
            file.path = extra.path;
            // The shard, not a copy of it.  Holding the shared_ptr keeps it
            // alive independently of the snapshot vector this loop walks.
            file.index_owner = extra.index;
            file.index_ptr = file.index_owner.get();
            files.push_back(std::move(file));
        }
    }

    // Be defensive for command calls that arrive before didOpen is processed.
    if (!seen.contains(uri) && asking_state)
        files.push_back(open_buffer_view(uri, {}, asking_state));

    // Nearest-first against the file this request is about.  Every consumer of
    // this vector resolves names by taking the first view that declares them --
    // build_design_lookup() fills its tables first-wins, build_hierarchy() and
    // find_hierarchy_roots() walk it in order -- so this order is what decides
    // which project a name belongs to.
    //
    // It was neither ranked nor stable: open buffers came first in `docs_`
    // iteration order, which is an unordered_map's bucket order, so with two
    // projects open Connect could resolve `fifo` into either one and change its
    // mind on any rehash.  Same rule and same scoring function as
    // go-to-definition.
    //
    // Dedup above is by URI and already done, so an open buffer still shadows
    // its own closed shard; ordering only decides between different files.
    if (asking_state)
        order_by_path_proximity(files, std::string_view(asking_state->normalized_path));
    return files;
}



static std::unordered_map<std::string, ResolvedInst>
build_hierarchy(const std::vector<FileView>& files) {
    std::unordered_map<std::string, ResolvedInst> resolved;
    std::unordered_map<std::string, std::vector<std::pair<const FileView*, const InstanceEntry*>>>
        by_parent_module;
    std::unordered_set<std::string> instantiated_modules;

    for (const auto& file : files) {
        for (const auto& inst : file.index_ref().instances) {
            by_parent_module[inst.parent_module].push_back({&file, &inst});
            instantiated_modules.insert(inst.module_name);
        }
    }

    struct Root { std::string path; std::string module; };
    std::vector<Root> frontier;
    for (const auto& file : files) {
        for (const auto& module : file.index_ref().modules) {
            if (!instantiated_modules.contains(module.name))
                frontier.push_back({module.name, module.name});
        }
    }
    // In a library-only or cyclic design every module can appear instantiated;
    // seed all modules so ConnectInfo still has useful instance choices.
    if (frontier.empty()) {
        for (const auto& file : files)
            for (const auto& module : file.index_ref().modules)
                frontier.push_back({module.name, module.name});
    }

    std::set<std::string> visited_roots;
    for (size_t idx = 0; idx < frontier.size(); ++idx) {
        const auto root = frontier[idx];
        if (!visited_roots.insert(root.path + "|" + root.module).second)
            continue;
        // A module that is its own ancestor is listed but not expanded: by name
        // alone a recursive module (ended by a generate condition the index
        // cannot evaluate) instantiates itself forever.
        bool repeats_ancestor = false;
        for (auto it = resolved.find(root.path); it != resolved.end() && !repeats_ancestor;
             it = resolved.find(it->second.parent_path))
            repeats_ancestor = it->second.parent_module == root.module;
        if (repeats_ancestor)
            continue;

        auto children = by_parent_module.find(root.module);
        if (children == by_parent_module.end())
            continue;
        for (const auto& [file, inst] : children->second) {
            const std::string child_path = root.path + "." + inst->instance_name;
            if (resolved.contains(child_path))
                continue;
            resolved.emplace(child_path, ResolvedInst{.path = child_path,
                                                      .inst_name = inst->instance_name,
                                                      .module_name = inst->module_name,
                                                      .parent_path = root.path,
                                                      .parent_module = root.module,
                                                      .file_uri = file->uri,
                                                      .entry = *inst});
            frontier.push_back({child_path, inst->module_name});
        }
    }
    return resolved;
}

static std::vector<std::pair<const FileView*, const ModuleEntry*>>
find_hierarchy_roots(const std::vector<FileView>& files) {
    std::unordered_set<std::string> instantiated_modules;
    for (const auto& file : files) {
        for (const auto& inst : file.index_ref().instances)
            instantiated_modules.insert(inst.module_name);
    }

    std::vector<std::pair<const FileView*, const ModuleEntry*>> roots;
    for (const auto& file : files) {
        for (const auto& module : file.index_ref().modules) {
            if (!instantiated_modules.contains(module.name))
                roots.push_back({&file, &module});
        }
    }

    // Library-only snippets and recursive/cyclic designs may have no obvious
    // top.  Match build_hierarchy()'s old behavior: expose every module as an
    // expandable seed so the UI can still browse something useful.
    if (roots.empty()) {
        for (const auto& file : files)
            for (const auto& module : file.index_ref().modules)
                roots.push_back({&file, &module});
    }
    return roots;
}


struct DesignLookup {
    std::unordered_map<std::string, const FileView*> module_file_by_name;
    std::unordered_map<std::string, const ModuleEntry*> module_by_name;
};

static DesignLookup build_design_lookup(const std::vector<FileView>& files) {
    DesignLookup lookup;
    for (const auto& file : files) {
        for (const auto& module : file.index_ref().modules) {
            // First definition wins, over a `files` that collect_files() has
            // ordered nearest-first, which is how this agrees with
            // go-to-definition about which project a name belongs to.  A file open in the editor still shadows its own
            // closed shard -- that dedup is by URI and happens during
            // collection -- so unsaved current text stays authoritative.
            lookup.module_file_by_name.emplace(module.name, &file);
            lookup.module_by_name.emplace(module.name, &module);
        }
        // Do not pre-group every instance in the project here.  Connect
        // preview/apply resolves only the requested source/destination routes,
        // so instance scans are deferred to the file that owns the current
        // parent module at each hierarchy step.
    }
    return lookup;
}

/// The module @p name names, or null.
///
/// Through the lookup, not by walking every FileView and asking each shard's
/// own table.  That walk was O(files) per call on a filelist that is thousands
/// of entries on a real design, and the call sites are not one apiece:
/// connect_apply_preview_json() makes seven, and single_interface_json() makes
/// one per sibling instance of the one being described.  It had already built a
/// DesignLookup for the hierarchy walk and then scanned past it.
///
/// Same answer: build_design_lookup() fills first-wins in `files` order, which
/// is what the scan returned.  That order is proximity to the requesting file,
/// so among two projects that both declare the name this resolves into the
/// asking file's own.
static const ModuleEntry* find_module(const DesignLookup& lookup, const std::string& name,
                                      const FileView** file_out = nullptr) {
    const auto it = lookup.module_by_name.find(name);
    if (it == lookup.module_by_name.end())
        return nullptr;
    if (file_out) {
        const auto file = lookup.module_file_by_name.find(name);
        if (file != lookup.module_file_by_name.end())
            *file_out = file->second;
    }
    return it->second;
}

static std::vector<std::string> split_hier_path(const std::string& path) {
    std::vector<std::string> parts;
    std::stringstream ss(path);
    std::string part;
    while (std::getline(ss, part, '.')) {
        if (!part.empty())
            parts.push_back(part);
    }
    return parts;
}

static std::optional<std::vector<ResolvedInst>> resolve_instance_route(
    const DesignLookup& lookup, const std::string& hierarchical_inst_path, std::string& error) {
    const auto parts = split_hier_path(hierarchical_inst_path);
    if (parts.size() < 2) {
        error = "instance '" + hierarchical_inst_path + "' not found";
        return std::nullopt;
    }

    const std::string root_module = parts.front();
    if (!lookup.module_by_name.contains(root_module)) {
        error = "root module '" + root_module + "' not found";
        return std::nullopt;
    }

    std::vector<ResolvedInst> route;
    std::string parent_path = root_module;
    std::string parent_module = root_module;
    for (size_t i = 1; i < parts.size(); ++i) {
        const auto module_file_it = lookup.module_file_by_name.find(parent_module);
        if (module_file_it == lookup.module_file_by_name.end()) {
            error = "module '" + parent_module + "' not found";
            return std::nullopt;
        }

        // Route-local hierarchy construction: inspect only the indexed file
        // that owns the current parent module, find the requested child
        // instance, then jump to that child module for the next segment.
        // This avoids building `top.*` paths for unrelated branches.
        const FileView* inst_file = module_file_it->second;
        const InstanceEntry* inst_entry = nullptr;
        for (const auto& inst : inst_file->index_ref().instances) {
            if (inst.parent_module == parent_module && inst.instance_name == parts[i]) {
                inst_entry = &inst;
                break;
            }
        }
        if (!inst_entry) {
            error = "instance '" + hierarchical_inst_path + "' not found";
            return std::nullopt;
        }

        const std::string child_path = parent_path + "." + inst_entry->instance_name;
        route.push_back(ResolvedInst{.path = child_path,
                                     .inst_name = inst_entry->instance_name,
                                     .module_name = inst_entry->module_name,
                                     .parent_path = parent_path,
                                     .parent_module = parent_module,
                                     .file_uri = inst_file->uri,
                                     .entry = *inst_entry});
        parent_path = child_path;
        parent_module = inst_entry->module_name;
    }
    return route;
}

static std::string resolved_inst_json(const ResolvedInst& inst) {
    return "{\"inst_name\":" + q(inst.inst_name) + ",\"module_name\":" + q(inst.module_name) +
           ",\"hierarchical_path\":" + q(inst.path) + ",\"file_uri\":" + q(inst.file_uri) + "}";
}

static std::string root_json(const FileView& file, const ModuleEntry& module) {
    // Roots are not instances that Connect can wire directly; they are lazy
    // hierarchy expansion anchors.  Keep the shape close to instance nodes so
    // the client can use one tree picker for both roots and children.
    return "{\"inst_name\":" + q(module.name) + ",\"module_name\":" + q(module.name) +
           ",\"hierarchical_path\":" + q(module.name) + ",\"file_uri\":" + q(file.uri) +
           ",\"root\":true}";
}

static std::vector<ResolvedInst> hierarchy_children_for_path(const std::vector<FileView>& files,
                                                             const std::string& parent_path,
                                                             std::string& error) {
    auto lookup = build_design_lookup(files);
    std::string parent_module = parent_path;
    std::string normalized_parent_path = parent_path;

    if (parent_path.empty()) {
        error = "parent hierarchy path is empty";
        return {};
    }

    const auto parts = split_hier_path(parent_path);
    if (parts.empty()) {
        error = "parent hierarchy path is empty";
        return {};
    }

    if (parts.size() == 1) {
        if (!lookup.module_by_name.contains(parts.front())) {
            error = "root module '" + parts.front() + "' not found";
            return {};
        }
        parent_module = parts.front();
        normalized_parent_path = parts.front();
    } else {
        auto route = resolve_instance_route(lookup, parent_path, error);
        if (!route || route->empty())
            return {};
        parent_module = route->back().module_name;
        normalized_parent_path = route->back().path;
    }

    const auto module_file_it = lookup.module_file_by_name.find(parent_module);
    if (module_file_it == lookup.module_file_by_name.end()) {
        error = "module '" + parent_module + "' not found";
        return {};
    }

    const FileView* inst_file = module_file_it->second;
    std::vector<ResolvedInst> children;
    for (const auto& inst : inst_file->index_ref().instances) {
        if (inst.parent_module != parent_module)
            continue;
        const std::string child_path = normalized_parent_path + "." + inst.instance_name;
        children.push_back(ResolvedInst{.path = child_path,
                                        .inst_name = inst.instance_name,
                                        .module_name = inst.module_name,
                                        .parent_path = normalized_parent_path,
                                        .parent_module = parent_module,
                                        .file_uri = inst_file->uri,
                                        .entry = inst});
    }
    return children;
}

static std::unordered_map<std::string, ResolvedInst> route_hierarchy_map(
    const std::vector<ResolvedInst>& source_route, const std::vector<ResolvedInst>& dest_route) {
    std::unordered_map<std::string, ResolvedInst> hierarchy;
    for (const auto& inst : source_route)
        hierarchy.emplace(inst.path, inst);
    for (const auto& inst : dest_route)
        hierarchy.emplace(inst.path, inst);
    return hierarchy;
}

static std::optional<PortEntry> port_on_module(const DesignLookup& lookup,
                                               const std::string& module_name,
                                               const std::string& port_name) {
    if (const auto* module = find_module(lookup, module_name)) {
        auto it = module->port_by_name.find(port_name);
        if (it != module->port_by_name.end() && !module->ports[it->second].is_parameter())
            return module->ports[it->second];
    }
    return std::nullopt;
}

static std::string decl_type_for_port(const PortEntry& port) {
    return port.decl_type.empty() ? port.type : port.decl_type;
}

static std::string signal_decl_type_for_port(const PortEntry& port) {
    // This is precomputed by SyntaxIndex from slang syntax node kinds.  Do not
    // infer net-vs-variable from textual prefixes here: `wire`, dimensions,
    // typedef names, and macros are source text, while the choice to generate a
    // variable bridge signal is a syntax fact.
    return port.signal_decl_type.empty() ? decl_type_for_port(port) : port.signal_decl_type;
}

/// The signal @p connection names: `.clk(clk)` and `.clk`, but no expression.
static const std::string& connected_signal(const NamedPortConn& connection) {
    return connection.by_name ? connection.port_name : connection.signal_name;
}

static bool syntax_fragment_edge_is_wordlike(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$' || c == '`';
}

static bool needs_space_between_syntax_fragments(std::string_view previous,
                                                 std::string_view next) {
    if (previous.empty() || next.empty())
        return false;
    const char prev = previous.back();
    const char curr = next.front();
    if (syntax_fragment_edge_is_wordlike(prev) && syntax_fragment_edge_is_wordlike(curr))
        return true;
    if (syntax_fragment_edge_is_wordlike(prev) && (curr == '[' || curr == '{'))
        return true;
    if (prev == ',')
        return true;
    return false;
}

static std::string token_text(const slang::parsing::Token& token) {
    if (!token || token.isMissing())
        return {};
    if (token.rawText().empty())
        return std::string(token.valueText());
    return std::string(token.rawText());
}

static std::string render_syntax_text(const slang::syntax::SyntaxNode& node) {
    std::string text;
    for (auto it = node.tokens_begin(); it != node.tokens_end(); ++it) {
        const auto fragment = token_text(*it);
        if (fragment.empty())
            continue;
        if (needs_space_between_syntax_fragments(text, fragment))
            text += ' ';
        text += fragment;
    }
    return trim_copy(std::move(text));
}

static std::string append_declarator_dimensions(std::string type,
                                                const slang::syntax::DeclaratorSyntax& declarator) {
    for (const auto* dimension : declarator.dimensions) {
        if (!dimension)
            continue;
        const auto rendered = render_syntax_text(*dimension);
        if (!rendered.empty())
            type += (type.empty() ? "" : " ") + rendered;
    }
    return trim_copy(std::move(type));
}

static std::string type_from_data_declaration(const slang::syntax::DataDeclarationSyntax& node,
                                              const slang::syntax::DeclaratorSyntax& declarator) {
    return append_declarator_dimensions(render_syntax_text(*node.type), declarator);
}

static std::string type_from_net_declaration(const slang::syntax::NetDeclarationSyntax& node,
                                             const slang::syntax::DeclaratorSyntax& declarator) {
    std::string type = token_text(node.netType);
    const auto data_type = render_syntax_text(*node.type);
    if (!data_type.empty())
        type += (type.empty() ? "" : " ") + data_type;
    return append_declarator_dimensions(std::move(type), declarator);
}

// ── The files to edit ─────────────────────────────────────────────────────────

/// The modules of @p tree called @p name, nested ones included.
static std::vector<const ModuleDeclarationSyntax*>
modules_named(const slang::syntax::SyntaxTree& tree, std::string_view name) {
    std::vector<const ModuleDeclarationSyntax*> out;
    auto visitor =
        slang::syntax::makeSyntaxVisitor([&](auto& self, const ModuleDeclarationSyntax& node) {
            if (node.header->name.valueText() == name)
                out.push_back(&node);
            self.visitDefault(node);
        });
    tree.root().visit(visitor);
    return out;
}

/// Calls @p on with each variable and net a member of @p module declares: the
/// member, the declarator, how many that member has, and the type.
template <typename F>
static void for_each_signal(const ModuleDeclarationSyntax& module, F&& on) {
    for (const auto* member : module.members) {
        if (const auto* data = member->as_if<slang::syntax::DataDeclarationSyntax>()) {
            for (const auto* declarator : data->declarators)
                on(*member, *declarator, data->declarators.size(),
                   type_from_data_declaration(*data, *declarator));
        } else if (const auto* net = member->as_if<slang::syntax::NetDeclarationSyntax>()) {
            for (const auto* declarator : net->declarators)
                on(*member, *declarator, net->declarators.size(),
                   type_from_net_declaration(*net, *declarator));
        }
    }
}

/// The types of the signals of a module, by name.
static std::unordered_map<std::string, std::string> signal_types(const FileView& file,
                                                                 const std::string& module_name) {
    std::unordered_map<std::string, std::string> types;
    if (file.state && file.state->tree)
        for (const auto* module : modules_named(*file.state->tree, module_name))
            for_each_signal(*module, [&](const auto&, const auto& declarator, size_t,
                                         std::string type) {
                types.emplace(declarator.name.valueText(), std::move(type));
            });
    for (const auto& module : file.index_ref().modules)
        if (module.name == module_name)
            for (const auto& port : module.ports)
                types.emplace(port.name, port.decl_type.empty() ? port.type : port.decl_type);
    // A file with no tree.
    for (const auto& value : file.index_ref().values)
        if (value.parent_scope.empty() || value.parent_scope == module_name)
            types.emplace(value.name, value.type);
    return types;
}

static std::string type_for_decl(std::string type) {
    type = trim_copy(type);
    if (type.empty())
        return "logic";
    // The UI may know the packed dimensions alone.
    return type.front() == '[' ? "logic " + type : type;
}

/// The name in a declaration, which its unpacked dimensions follow.
static std::string with_unpacked(const std::string& name, const std::string& unpacked) {
    const auto written = syntax_edit::written_name(name);
    return unpacked.empty() ? written : written + (written.ends_with(' ') ? "" : " ") + unpacked;
}

struct ModulePortAddition {
    std::string direction;
    std::string type;
    std::string name;
    std::string unpacked;

    std::string text() const {
        return direction + " " + type_for_decl(type) + " " + with_unpacked(name, unpacked);
    }
};

/// The edits of one request, made on the syntax trees of their files.
class Editor {
  public:
    explicit Editor(const Analyzer& analyzer) : analyzer_(analyzer) {}

    /// An instance as its file writes it.
    struct Instance {
        const FileView* file;
        const slang::syntax::HierarchicalInstanceSyntax* node;
        size_t offset; // of its name
    };

    Instance instance(const FileView& file, const InstanceEntry& entry) {
        const auto& source = open(file);
        const slang::syntax::HierarchicalInstanceSyntax* found = nullptr;
        auto visitor = slang::syntax::makeSyntaxVisitor(
            [&](auto&, const slang::syntax::HierarchicalInstanceSyntax& node) {
                if (node.decl && node.decl->name.valueText() == entry.instance_name &&
                    token_pos_line1_col0(source.doc.sm, node.decl->name).first == entry.line)
                    found = &node;
            });
        source.state->tree->root().visit(visitor);
        if (!found)
            throw Refusal{"'" + entry.instance_name + "' is not in " +
                          basename_from_uri(file.uri) + " any more"};
        const auto at = source.doc.find(*found);
        if (!at)
            throw Refusal{"an include file writes '" + entry.instance_name + "'"};
        return {&file, found, at->begin};
    }

    std::string connected_to(const Instance& instance, const std::string& port,
                             std::span<const std::string> ports) {
        return instance_edit::connected_to(open(*instance.file).doc, *instance.node, port, ports);
    }

    void connect(const Instance& instance, const std::vector<Wanted>& wanted,
                 std::span<const std::string> ports) {
        try {
            add(*instance.file, instance_edit::set_connections(open(*instance.file).doc,
                                                               *instance.node, wanted, ports));
        } catch (const Refusal& refusal) {
            throw Refusal{"cannot connect " + std::string(instance.node->decl->name.valueText()) +
                          ": " + refusal.reason};
        }
    }

    /// Declares @p name in @p module, before the members of @p users.  Returns
    /// the 1-based line it goes to, or nullopt when the module has the name.
    std::optional<int> declare(const FileView& file, const ModuleEntry& module,
                               const std::string& name, const std::string& type,
                               const std::string& unpacked, const std::vector<Instance>& users) {
        const auto& source = open(file);
        const auto& node = declaration_of(source, module);
        const std::set<std::string> names{std::string(bare_port_name(name))};
        if (syntax_edit::declared_names(node).contains(*names.begin()))
            return std::nullopt;
        const auto uses = [&](const MemberSyntax& member) {
            const auto range = source.doc.find(member);
            return syntax_edit::count_uses(member, names) > 0 ||
                   std::ranges::any_of(users, [&](const Instance& user) {
                       return user.file == &file && range && range->contains(user.offset);
                   });
        };
        const auto line = type_for_decl(type) + " " + with_unpacked(name, unpacked) + ";";
        add(file, {syntax_edit::declare(source.doc, node, uses, {line})});
        return edits_.back().begin.first + 1;
    }

    void add_ports(const FileView& file, const ModuleEntry& module,
                   const std::vector<ModulePortAddition>& ports) {
        using namespace slang::syntax;
        const auto& [state, doc] = open(file);
        const auto& header = *declaration_of(open(file), module).header;
        const auto semi = doc.typed(header.semi);
        std::vector<std::string> texts, names;
        for (const auto& port : ports) {
            texts.push_back(port.text());
            names.push_back(syntax_edit::written_name(port.name));
        }

        if (!header.ports) {
            std::string list = "(";
            for (size_t i = 0; i < texts.size(); ++i)
                list += (i > 0 ? ",\n" : "\n") + doc.indent_at(semi.begin) + "    " + texts[i];
            add(file, {{{semi.begin, semi.begin}, list + "\n" + doc.indent_at(semi.begin) + ")"}});
            return;
        }
        const auto append = [&](const auto& list, const std::vector<std::string>& items) {
            syntax_edit::List at{.open = doc.typed(list.openParen),
                                 .close = doc.typed(list.closeParen)};
            for (size_t i = 0; i < list.ports.getChildCount(); ++i) {
                const auto child = list.ports.getChild(i);
                if (child.isToken())
                    at.comma = true;
                else if (child.node() && child.node()->kind != SyntaxKind::EmptyNonAnsiPort) {
                    at.last = doc.spelled(*child.node());
                    at.comma = false;
                }
            }
            add(file, syntax_edit::append_to_list(doc, at, items));
            return at.last.has_value();
        };
        if (const auto* ansi = header.ports->as_if<AnsiPortListSyntax>()) {
            append(*ansi, texts);
        } else if (const auto* plain = header.ports->as_if<NonAnsiPortListSyntax>()) {
            const bool has_ports = std::ranges::any_of(
                plain->ports, [](const auto* p) { return p->kind != SyntaxKind::EmptyNonAnsiPort; });
            append(*plain, has_ports ? names : texts);
            if (!has_ports)
                return;
            for (auto& text : texts)
                text += ";";
            const auto& members = declaration_of(open(file), module).members;
            const auto first = members.empty() ? std::nullopt : doc.find(*members[0]);
            add(file, {syntax_edit::insert_lines_after(
                          doc, semi.end, texts,
                          first && doc.starts_line(first->begin) ? doc.indent_at(first->begin)
                                                                 : "")});
        } else {
            throw Refusal{"the port list of '" + module.name + "' is '(.*)'"};
        }
    }

    /// Removes the declaration of @p name from @p module when only the
    /// @p disconnected connections used it.
    void remove_unused(const FileView& file, const ModuleEntry& module, const std::string& name,
                       size_t disconnected) {
        const auto& source = open(file);
        const auto& doc = source.doc;
        const auto& node = declaration_of(source, module);
        const MemberSyntax* declaration = nullptr;
        for_each_signal(node, [&](const MemberSyntax& member, const auto& declarator, size_t count,
                                  const std::string&) {
            if (count == 1 && !declarator.initializer && declarator.name.valueText() == name)
                declaration = &member;
        });
        if (!declaration || syntax_edit::count_uses(node, {name}) > disconnected)
            return;
        // `.*` may use it without a word, and so may another build.
        bool wildcard = false;
        auto visitor = slang::syntax::makeSyntaxVisitor(
            [&](auto&, const slang::syntax::WildcardPortConnectionSyntax&) { wildcard = true; });
        node.visit(visitor);
        for (const auto& chain : syntax_edit::conditional_chains(doc, node))
            wildcard = wildcard || doc.slice(chain).find(name) != std::string::npos;
        const auto range = doc.find(*declaration);
        if (wildcard || !range)
            return;
        auto [begin, end] = *range;
        size_t rest = end;
        while (rest < doc.text.size() && (doc.text[rest] == ' ' || doc.text[rest] == '\t' ||
                                          doc.text[rest] == '\r'))
            ++rest;
        if (doc.starts_line(begin) && rest < doc.text.size() && doc.text[rest] == '\n') {
            begin -= doc.indent_at(begin).size();
            end = rest + 1;
        }
        add(file, {{{begin, end}, ""}});
    }

    const std::vector<TextEdit>& edits() const { return edits_; }

  private:
    struct Source {
        std::shared_ptr<const DocumentState> state;
        Document doc;
    };

    /// The open buffer, or the file on disk read and parsed for this request.
    const Source& open(const FileView& file) {
        if (const auto it = sources_.find(file.uri); it != sources_.end())
            return it->second;
        auto state = file.state ? file.state : analyzer_.parsed_file_sync(file.path);
        const auto doc = state ? Document::of(*state) : std::nullopt;
        if (!doc)
            throw Refusal{basename_from_uri(file.uri) + " cannot be read"};
        return sources_.emplace(file.uri, Source{std::move(state), *doc}).first->second;
    }

    static const ModuleDeclarationSyntax& declaration_of(const Source& source,
                                                         const ModuleEntry& module) {
        const auto found = modules_named(*source.state->tree, module.name);
        for (const auto* node : found)
            if (token_pos_line1_col0(source.doc.sm, node->header->name).first == module.line)
                return *node;
        throw Refusal{"module '" + module.name + "' is not where it was read"};
    }

    void add(const FileView& file, std::vector<syntax_edit::Edit> edits) {
        const auto& doc = open(file).doc;
        for (auto& edit : edits)
            edits_.push_back({file.uri, doc.position(edit.range.begin),
                              doc.position(edit.range.end), std::move(edit.text)});
    }

    const Analyzer& analyzer_;
    std::unordered_map<std::string, Source> sources_;
    std::vector<TextEdit> edits_;
};

/// The ports of @p module in order, empty where that is not certain.
static std::vector<std::string> ordered_ports(const ModuleEntry* module) {
    std::vector<std::string> names;
    if (module && module->port_order.status == PortOrderStatus::Known)
        for (const auto& slot : module->port_order.slots)
            names.emplace_back(bare_port_name(slot.name));
    return names;
}

static void check_new_name(const std::string& name) {
    if (!is_free_identifier(name))
        throw Refusal{"`" + name + "` is not an identifier"};
}

static std::string workspace_edit_json(const std::vector<TextEdit>& edits) {
    if (edits.empty())
        return "null";
    std::map<std::string, std::vector<TextEdit>> by_uri;
    for (const auto& e : edits)
        by_uri[e.uri].push_back(e);
    std::string out = "{\"changes\":{";
    bool first_uri = true;
    for (const auto& [uri, uri_edits] : by_uri) {
        if (!first_uri)
            out += ",";
        first_uri = false;
        out += q(uri) + ":[";
        for (size_t i = 0; i < uri_edits.size(); ++i) {
            const auto& e = uri_edits[i];
            if (i)
                out += ",";
            out += "{\"range\":{\"start\":{\"line\":" + std::to_string(e.begin.first) +
                   ",\"character\":" + std::to_string(e.begin.second) + "},\"end\":{\"line\":" +
                   std::to_string(e.end.first) + ",\"character\":" + std::to_string(e.end.second) +
                   "}},\"newText\":" + q(e.text) + "}";
        }
        out += "]";
    }
    out += "}}";
    return out;
}

static std::string error_json(const std::string& msg) { return "{\"error\":" + q(msg) + "}"; }

static std::string preview_json(const std::string& wire_name, const std::string& wire_type,
                                const std::string& lca_module,
                                const std::vector<PreviewEdit>& edits,
                                const std::vector<std::string>& warnings) {
    std::string out = "{\"wire_name\":" + q(wire_name) + ",\"wire_type\":" + q(wire_type) +
                      ",\"lca_module\":" + q(lca_module) + ",\"edits\":[";
    for (size_t i = 0; i < edits.size(); ++i) {
        if (i)
            out += ",";
        out += "{\"file\":" + q(edits[i].file) + ",\"line\":" + std::to_string(edits[i].line) +
               ",\"description\":" + q(edits[i].description) +
               ",\"is_warning\":" + (edits[i].warning ? "true" : "false") + "}";
    }
    out += "],\"warnings\":[";
    for (size_t i = 0; i < warnings.size(); ++i) {
        if (i)
            out += ",";
        out += q(warnings[i]);
    }
    out += "]}";
    return out;
}

static std::vector<std::string> path_pairs_to_lca(std::string path, const std::string& lca) {
    std::vector<std::string> children;
    while (path != lca && path.find('.') != std::string::npos) {
        children.push_back(path);
        path = path.substr(0, path.find_last_of('.'));
    }
    return children;
}

static std::string lca_path(std::string a, std::string b) {
    if (a.find('.') == std::string::npos || b.find('.') == std::string::npos)
        return {};
    a = a.substr(0, a.find_last_of('.'));
    b = b.substr(0, b.find_last_of('.'));
    std::vector<std::string> ap, bp;
    std::stringstream as(a), bs(b);
    std::string part;
    while (std::getline(as, part, '.')) ap.push_back(part);
    while (std::getline(bs, part, '.')) bp.push_back(part);
    std::string out;
    for (size_t i = 0; i < std::min(ap.size(), bp.size()) && ap[i] == bp[i]; ++i) {
        if (!out.empty())
            out += ".";
        out += ap[i];
    }
    return out;
}

struct ConnectBuildResult {
    std::string error;
    std::string wire_type;
    std::string wire_unpacked; // the dimensions behind its name
    std::string lca_module;
    std::vector<TextEdit> edits;
    std::vector<PreviewEdit> preview;
    std::vector<std::string> warnings;
};

static ConnectBuildResult build_connect(const Analyzer& analyzer, const std::string& uri,
                                        const std::string& source_path,
                                        const std::string& source_port,
                                        const std::string& dest_path,
                                        const std::string& dest_port,
                                        const std::string& wire_name,
                                        const std::vector<std::string>& source_boundary_ports = {},
                                        const std::vector<std::string>& dest_boundary_ports = {}) {
    ConnectBuildResult r;
    check_new_name(wire_name);
    auto files = collect_files(analyzer, uri);
    const auto lookup = build_design_lookup(files);

    // Preview/apply only needs the two requested instance routes.  Avoid
    // expanding every possible hierarchical path in the project; resolving
    // `top.u_a.u_leaf` is just a step-by-step walk through indexed instances:
    // root module -> child instance -> child module -> ... .
    auto source_route = resolve_instance_route(lookup, source_path, r.error);
    if (!source_route || source_route->empty())
        return r;
    auto dest_route = resolve_instance_route(lookup, dest_path, r.error);
    if (!dest_route || dest_route->empty())
        return r;
    auto hierarchy = route_hierarchy_map(*source_route, *dest_route);

    // From here on the routes' own spelling is the path, not the caller's.
    //
    // resolve_instance_route() splits on '.' and drops empty segments, so
    // `top..u_src` and `top.u_src.` both resolve -- to a route whose path is
    // `top.u_src`.  Everything downstream keys on that spelling: the hierarchy
    // map, the common-ancestor walk, and the step lists.  Carrying the caller's
    // text instead made a client typo miss every one of them, starting with a
    // map lookup that threw std::out_of_range and left the request answered with
    // a bare null instead of the error shape every other failure here returns.
    const std::string& source_key = source_route->back().path;
    const std::string& dest_key = dest_route->back().path;

    const auto src_it = hierarchy.find(source_key);
    const auto dst_it = hierarchy.find(dest_key);
    if (src_it == hierarchy.end() || dst_it == hierarchy.end()) {
        r.error = "instance '" + (src_it == hierarchy.end() ? source_path : dest_path) +
                  "' not found";
        return r;
    }
    const auto& src = src_it->second;
    const auto& dst = dst_it->second;
    auto sp = port_on_module(lookup, src.module_name, source_port);
    auto dp = port_on_module(lookup, dst.module_name, dest_port);
    if (sp && sp->direction != "output") {
        r.error = "port '" + source_port + "' is not an output port";
        return r;
    }
    if (dp && dp->direction != "input") {
        r.error = "port '" + dest_port + "' is not an input port";
        return r;
    }

    // Leaf ports can be typed as new names from the UI.  Existing source
    // output type is best; otherwise use an existing destination input type if
    // present, and fall back to a scalar logic declaration for entirely new
    // leaf-to-leaf connections.
    r.wire_type = "logic";
    const auto wire_as = [&](const PortEntry& port) {
        if (auto type = signal_decl_type_for_port(port); !type.empty()) {
            r.wire_type = std::move(type);
            r.wire_unpacked = port.unpacked_dimensions;
        }
    };
    if (sp)
        wire_as(*sp);
    else if (dp)
        wire_as(*dp);

    if (sp && dp && decl_type_for_port(*sp) != decl_type_for_port(*dp))
        r.warnings.push_back("type mismatch: source port '" + decl_type_for_port(*sp) + "' vs dest port '" + decl_type_for_port(*dp) + "' — using source type");
    const std::string lca = lca_path(source_key, dest_key);
    if (lca.empty()) { r.error = "no common ancestor found"; return r; }
    const auto root_mod = lca.substr(lca.find_last_of('.') == std::string::npos ? 0 : lca.find_last_of('.') + 1);
    const auto lca_it = hierarchy.find(lca);
    r.lca_module = lca_it != hierarchy.end() ? lca_it->second.module_name : root_mod;

    auto source_steps = path_pairs_to_lca(source_key, lca);
    auto dest_steps = path_pairs_to_lca(dest_key, lca);
    const size_t needed_source_ports = source_steps.empty() ? 0 : source_steps.size() - 1;
    const size_t needed_dest_ports = dest_steps.empty() ? 0 : dest_steps.size() - 1;
    if (source_boundary_ports.size() < needed_source_ports) {
        r.error = "missing source hierarchy port choices: expected " +
                  std::to_string(needed_source_ports) + ", got " +
                  std::to_string(source_boundary_ports.size());
        return r;
    }
    if (dest_boundary_ports.size() < needed_dest_ports) {
        r.error = "missing destination hierarchy port choices: expected " +
                  std::to_string(needed_dest_ports) + ", got " +
                  std::to_string(dest_boundary_ports.size());
        return r;
    }

    // If the user routes through existing hierarchy boundary ports, size the
    // LCA bridge wire from those boundary ports rather than from the leaf cell
    // pin.  In the demo case `inv.o` is 1 bit, but `memory.o_data` is the real
    // exported bus that should determine the top-level bridge declaration.
    const auto boundary_child = [&](const std::vector<std::string>& steps) -> const ResolvedInst* {
        if (steps.empty())
            return nullptr;
        const auto it = hierarchy.find(steps.front());
        return it == hierarchy.end() ? nullptr : &it->second;
    };
    if (!source_boundary_ports.empty()) {
        if (const auto* child = boundary_child(source_steps)) {
            if (auto bp = port_on_module(lookup, child->parent_module,
                                         source_boundary_ports.front()))
                wire_as(*bp);
        }
    } else if (!dest_boundary_ports.empty()) {
        if (const auto* child = boundary_child(dest_steps)) {
            if (auto bp = port_on_module(lookup, child->parent_module,
                                         dest_boundary_ports.front()))
                wire_as(*bp);
        }
    }

    auto file_by_uri = std::unordered_map<std::string, const FileView*>();
    for (const auto& f : files)
        file_by_uri.emplace(f.uri, &f);

    Editor editor(analyzer);
    struct InstanceEditGroup {
        Editor::Instance instance;
        const ModuleEntry* module{nullptr};
        std::vector<Wanted> wanted;
    };
    std::vector<InstanceEditGroup> instance_edit_groups;
    std::unordered_map<std::string, size_t> instance_group_by_key;

    struct PendingModulePortEdits {
        const FileView* file{nullptr};
        const ModuleEntry* module{nullptr};
        std::vector<ModulePortAddition> ports;
    };
    std::vector<PendingModulePortEdits> pending_module_ports;
    std::unordered_map<std::string, size_t> pending_module_port_by_key;

    auto instance_group_key = [](const ResolvedInst& inst) {
        return inst.file_uri + "|" + inst.parent_module + "|" + inst.inst_name + "|" +
               std::to_string(inst.entry.start_line) + "|" + std::to_string(inst.entry.end_line);
    };

    auto add_step = [&](const ResolvedInst& inst, const std::string& port,
                        const std::string& signal, bool warn_override) {
        const auto* f = file_by_uri[inst.file_uri];
        const auto key = instance_group_key(inst);
        auto [it, inserted] = instance_group_by_key.emplace(key, instance_edit_groups.size());
        if (inserted)
            instance_edit_groups.push_back({.instance = editor.instance(*f, inst.entry),
                                            .module = find_module(lookup, inst.module_name)});
        auto& group = instance_edit_groups[it->second];
        // A port that is still to be added has nothing connected to it.
        const auto old = port_on_module(lookup, inst.module_name, port)
                             ? editor.connected_to(group.instance, port, ordered_ports(group.module))
                             : std::string{};
        group.wanted.push_back({port, signal});
        if (!old.empty() && warn_override)
            r.warnings.push_back(inst.path + "." + port + " was connected to '" + old +
                                 "' — will override");
        r.preview.push_back(PreviewEdit{basename_from_uri(f->uri), inst.entry.start_line + 1,
                                        "connect " + inst.path + "." + port + "(" + signal + ")" +
                                            (old.empty() ? "" : " [overrides " + old + "]"),
                                        !old.empty()});
    };

    // Adds the port to its module, unless that has it.
    const auto add_port = [&](const std::string& module_name, const std::string& direction,
                              const std::string& name, const std::string& reason) {
        const FileView* file = nullptr;
        const auto* module = find_module(lookup, module_name, &file);
        if (!module || !file)
            throw Refusal{"module '" + module_name + "' not found"};
        if (const auto it = module->port_by_name.find(name); it != module->port_by_name.end()) {
            const auto& port = module->ports[it->second];
            if (port.is_parameter())
                throw Refusal{"'" + name + "' is a parameter of '" + module_name + "'"};
            if (port.direction != direction && port.direction != "inout")
                throw Refusal{"port '" + name + "' of '" + module_name + "' is not an " +
                              direction + " port"};
            return;
        }
        check_new_name(name);
        const auto [it, inserted] = pending_module_port_by_key.emplace(
            file->uri + "|" + module_name, pending_module_ports.size());
        if (inserted)
            pending_module_ports.push_back({.file = file, .module = module});
        auto& ports = pending_module_ports[it->second].ports;
        for (const auto& existing : ports) {
            if (existing.name != name)
                continue;
            if (existing.direction != direction)
                throw Refusal{"'" + name + "' cannot be an input and an output of '" +
                              module_name + "'"};
            return;
        }
        ports.push_back({direction, r.wire_type, name, r.wire_unpacked});
        r.preview.push_back(PreviewEdit{basename_from_uri(file->uri), 0,
                                        "add " + direction + " " + r.wire_type + " " +
                                            with_unpacked(name, r.wire_unpacked) + " to " +
                                            module_name + reason,
                                        false});
    };

    if (!sp)
        add_port(src.module_name, "output", source_port, " for " + src.path);
    if (!dp)
        add_port(dst.module_name, "input", dest_port, " for " + dst.path);

    // Source side: export the selected leaf output upward through each ancestor
    // module port chosen by the user.  The final child-of-LCA instance connects
    // to the LCA-local bridge wire.
    for (size_t i = 0; i < source_steps.size(); ++i) {
        const auto& inst = hierarchy.at(source_steps[i]);
        const std::string inst_port = (i == 0) ? source_port : source_boundary_ports[i - 1];
        const std::string signal = (i + 1 < source_steps.size()) ? source_boundary_ports[i]
                                                                 : wire_name;
        add_step(inst, inst_port, signal, i == 0);
        if (i + 1 < source_steps.size())
            add_port(inst.parent_module, "output", source_boundary_ports[i], "");
    }

    // Destination side: import the LCA-local bridge wire downward through each
    // user-chosen ancestor input port until the selected leaf input is driven.
    for (size_t i = 0; i < dest_steps.size(); ++i) {
        const auto& inst = hierarchy.at(dest_steps[i]);
        const std::string inst_port = (i == 0) ? dest_port : dest_boundary_ports[i - 1];
        const std::string signal = (i + 1 < dest_steps.size()) ? dest_boundary_ports[i]
                                                               : wire_name;
        add_step(inst, inst_port, signal, i == 0);
        if (i + 1 < dest_steps.size())
            add_port(inst.parent_module, "input", dest_boundary_ports[i], "");
    }

    for (const auto& pending : pending_module_ports)
        editor.add_ports(*pending.file, *pending.module, pending.ports);

    std::vector<Editor::Instance> users;
    for (const auto& group : instance_edit_groups) {
        auto ports = ordered_ports(group.module);
        for (const auto& pending : pending_module_ports)
            if (pending.module == group.module && !ports.empty())
                for (const auto& port : pending.ports)
                    ports.push_back(port.name);
        editor.connect(group.instance, group.wanted, ports);
        users.push_back(group.instance);
    }

    const FileView* lca_file = nullptr;
    if (const auto* module = find_module(lookup, r.lca_module, &lca_file)) {
        if (const auto line = editor.declare(*lca_file, *module, wire_name, r.wire_type,
                                             r.wire_unpacked, users))
            r.preview.push_back(PreviewEdit{basename_from_uri(lca_file->uri), *line,
                                            "declare " + r.wire_type + " " +
                                                with_unpacked(wire_name, r.wire_unpacked) +
                                                " in " + r.lca_module,
                                            false});
    }
    r.edits = editor.edits();
    return r;
}

/// The same, with why there is no edit as its error.
static ConnectBuildResult try_connect(const auto&... args) {
    try {
        return build_connect(args...);
    } catch (const Refusal& refusal) {
        ConnectBuildResult r;
        r.error = refusal.reason;
        return r;
    }
}

static std::string module_ports_json(const ModuleEntry& module, bool type_key_str = false) {
    std::string out = "[";
    for (const auto& p : module.ports) {
        if (p.is_parameter())
            continue;
        if (out.size() > 1)
            out += ",";
        out += "{\"name\":" + q(p.name) + ",\"direction\":" + q(p.direction) +
               (type_key_str ? ",\"type_str\":" : ",\"type\":") + q(decl_type_for_port(p)) + "}";
    }
    out += "]";
    return out;
}

struct FoundInstance {
    const FileView* file;
    const InstanceEntry* entry;
};

/// The instances called @p name, those of the file at @p uri first.
static std::vector<FoundInstance> instances_named(const std::vector<FileView>& files,
                                                  const std::string& uri,
                                                  const std::string& name) {
    std::vector<FoundInstance> out;
    for (const bool asking : {true, false})
        for (const auto& file : files)
            if ((file.uri == uri) == asking)
                for (const auto& inst : file.index_ref().instances)
                    if (inst.instance_name == name)
                        out.push_back({&file, &inst});
    return out;
}

/// The module of @p file whose text holds @p inst.
static const ModuleEntry* module_around(const FileView& file, const InstanceEntry& inst) {
    const ModuleEntry* found = nullptr;
    for (const auto& module : file.index_ref().modules)
        if (module.name == inst.parent_module && (!found || module.line <= inst.line))
            found = &module;
    return found;
}

/// Two instances of one module, which a wire of that module can connect.
static std::pair<FoundInstance, FoundInstance> instance_pair(const std::vector<FileView>& files,
                                                             const std::string& uri,
                                                             const std::string& name1,
                                                             const std::string& name2) {
    const auto seconds = instances_named(files, uri, name2);
    const auto firsts = instances_named(files, uri, name1);
    for (const auto& first : firsts)
        for (const auto& second : seconds)
            if (first.file == second.file && first.entry != second.entry &&
                first.entry->parent_module == second.entry->parent_module)
                return {first, second};
    if (firsts.empty() || seconds.empty())
        throw Refusal{"instance not found"};
    throw Refusal{"'" + name1 + "' and '" + name2 + "' are not in one module"};
}

} // namespace

std::string connect_info_json(const Analyzer& analyzer, const std::string& uri,
                              bool lazy_hierarchy) {
    auto files = collect_files(analyzer, uri);
    const auto hierarchy = lazy_hierarchy ? std::unordered_map<std::string, ResolvedInst>{}
                                          : build_hierarchy(files);
    std::string out = "{\"modules\":{";
    bool first_mod = true;
    for (const auto& file : files) {
        for (const auto& module : file.index_ref().modules) {
            if (!first_mod)
                out += ",";
            first_mod = false;
            out += q(module.name) + ":{\"ports\":" + module_ports_json(module, true) + ",\"instances\":[";
            bool first_inst = true;
            for (const auto& [path, inst] : hierarchy) {
                if (inst.module_name != module.name)
                    continue;
                if (!first_inst)
                    out += ",";
                first_inst = false;
                out += resolved_inst_json(inst);
            }
            out += "]}";
        }
    }
    out += "}";
    if (lazy_hierarchy) {
        out += ",\"roots\":[";
        bool first_root = true;
        for (const auto& [file, module] : find_hierarchy_roots(files)) {
            if (!first_root)
                out += ",";
            first_root = false;
            out += root_json(*file, *module);
        }
        out += "]";
    }
    out += "}";
    return out;
}

std::string connect_hierarchy_children_json(const Analyzer& analyzer, const std::string& uri,
                                            const std::string& parent_path) {
    auto files = collect_files(analyzer, uri);
    if (parent_path.empty()) {
        std::string out = "{\"children\":[";
        bool first = true;
        for (const auto& [file, module] : find_hierarchy_roots(files)) {
            if (!first)
                out += ",";
            first = false;
            out += root_json(*file, *module);
        }
        out += "]}";
        return out;
    }

    std::string error;
    auto children = hierarchy_children_for_path(files, parent_path, error);
    if (!error.empty())
        return "{\"error\":" + q(error) + "}";

    std::string out = "{\"children\":[";
    for (size_t i = 0; i < children.size(); ++i) {
        if (i)
            out += ",";
        out += resolved_inst_json(children[i]);
    }
    out += "]}";
    return out;
}

std::string connect_apply_preview_json(const Analyzer& analyzer, const std::string& uri,
                                       const std::string& source_path,
                                       const std::string& source_port,
                                       const std::string& dest_path,
                                       const std::string& dest_port,
                                       const std::string& wire_name,
                                       const std::vector<std::string>& source_boundary_ports,
                                       const std::vector<std::string>& dest_boundary_ports) {
    auto r = try_connect(analyzer, uri, source_path, source_port, dest_path, dest_port,
                         wire_name, source_boundary_ports, dest_boundary_ports);
    if (!r.error.empty())
        return error_json(r.error);
    return preview_json(wire_name, r.wire_type, r.lca_module, r.preview, r.warnings);
}

std::string connect_apply_edit_json(const Analyzer& analyzer, const std::string& uri,
                                    const std::string& source_path,
                                    const std::string& source_port,
                                    const std::string& dest_path,
                                    const std::string& dest_port,
                                    const std::string& wire_name,
                                    const std::vector<std::string>& source_boundary_ports,
                                    const std::vector<std::string>& dest_boundary_ports) {
    auto r = try_connect(analyzer, uri, source_path, source_port, dest_path, dest_port,
                         wire_name, source_boundary_ports, dest_boundary_ports);
    if (!r.error.empty())
        return error_json(r.error);
    return workspace_edit_json(r.edits);
}

std::string interface_json(const Analyzer& analyzer, const std::string& uri,
                           const std::string& inst1_name, const std::string& inst2_name) try {
    auto files = collect_files(analyzer, uri);
    const auto lookup = build_design_lookup(files);
    const auto [a, b] = instance_pair(files, uri, inst1_name, inst2_name);
    const auto& inst1 = *a.entry;
    const auto& inst2 = *b.entry;
    auto types = signal_types(*a.file, inst1.parent_module);
    const auto* mod1 = find_module(lookup, inst1.module_name);
    const auto* mod2 = find_module(lookup, inst2.module_name);
    if (!mod1 || !mod2)
        return error_json("module not found");

    std::map<std::string, std::string> port2_of;
    for (const auto& c : inst2.connections)
        port2_of[connected_signal(c)] = c.port_name;

    std::string out = "{\"inst1\":{\"name\":" + q(inst1_name) + ",\"ports\":" + module_ports_json(*mod1) +
                      "},\"inst2\":{\"name\":" + q(inst2_name) + ",\"ports\":" + module_ports_json(*mod2) +
                      "},\"connections\":[";
    bool first = true;
    for (const auto& c1 : inst1.connections) {
        const auto& signal = connected_signal(c1);
        if (!first)
            out += ",";
        first = false;
        out += "{\"inst1_port\":" + q(c1.port_name) +
               ",\"inst2_port\":" + q(signal.empty() ? std::string{} : port2_of[signal]) +
               ",\"signal\":" + q(signal) + ",\"signal_type\":" + q(types[signal]) + "}";
    }
    out += "]}";
    return out;
} catch (const Refusal& refusal) {
    return error_json(refusal.reason);
}

std::string single_interface_json(const Analyzer& analyzer, const std::string& uri,
                                  const std::string& inst_name) {
    auto files = collect_files(analyzer, uri);
    const auto lookup = build_design_lookup(files);
    const auto found = instances_named(files, uri, inst_name);
    if (found.empty())
        return error_json("instance '" + inst_name + "' not found");
    const auto& file = *found.front().file;
    const auto& inst = *found.front().entry;
    auto types = signal_types(file, inst.parent_module);
    const auto* mod = find_module(lookup, inst.module_name);
    if (!mod)
        return error_json("module not found");

    std::map<std::string, std::string> signal_of;
    for (const auto& c : inst.connections)
        signal_of[c.port_name] = connected_signal(c);

    std::multimap<std::string, std::tuple<std::string, std::string, std::string, std::string>> others;
    for (const auto& other : file.index_ref().instances) {
        if (other.instance_name == inst.instance_name || other.parent_module != inst.parent_module)
            continue;
        const auto* omod = find_module(lookup, other.module_name);
        for (const auto& c : other.connections) {
            std::string dir, typ;
            if (omod) {
                auto pit = omod->port_by_name.find(c.port_name);
                if (pit != omod->port_by_name.end()) {
                    dir = omod->ports[pit->second].direction;
                    typ = decl_type_for_port(omod->ports[pit->second]);
                }
            }
            others.emplace(connected_signal(c), std::make_tuple(other.instance_name, c.port_name, dir, typ));
        }
    }

    std::string out = "{\"inst\":{\"name\":" + q(inst_name) + "},\"rows\":[";
    bool first = true;
    for (const auto& p : mod->ports) {
        if (p.is_parameter())
            continue;
        const auto& sig = signal_of[p.name];
        auto range = others.equal_range(sig);
        bool any = sig.empty() ? false : range.first != range.second;
        if (!any) {
            if (!first) out += ","; first = false;
            out += "{\"port_name\":" + q(p.name) + ",\"port_type\":" + q(decl_type_for_port(p)) + ",\"port_dir\":" + q(p.direction) +
                   ",\"signal\":" + q(sig) + ",\"signal_type\":" + q(types[sig]) +
                   ",\"other_inst\":\"\",\"other_port\":\"\",\"other_dir\":\"\",\"other_type\":\"\"}";
        } else {
            for (auto it = range.first; it != range.second; ++it) {
                const auto& [oi, op, od, ot] = it->second;
                if (!first) out += ","; first = false;
                out += "{\"port_name\":" + q(p.name) + ",\"port_type\":" + q(decl_type_for_port(p)) + ",\"port_dir\":" + q(p.direction) +
                       ",\"signal\":" + q(sig) + ",\"signal_type\":" + q(types[sig]) +
                       ",\"other_inst\":" + q(oi) + ",\"other_port\":" + q(op) + ",\"other_dir\":" + q(od) +
                       ",\"other_type\":" + q(ot) + "}";
            }
        }
    }
    out += "]}";
    return out;
}

std::string interface_connect_edit_json(const Analyzer& analyzer, const std::string& uri,
                                        const std::string& inst1_name,
                                        const std::string& inst2_name,
                                        const std::string& inst1_port,
                                        const std::string& inst2_port,
                                        const std::string& wire_name,
                                        const std::string& wire_type) try {
    check_new_name(wire_name);
    auto files = collect_files(analyzer, uri);
    const auto lookup = build_design_lookup(files);
    const auto [a, b] = instance_pair(files, uri, inst1_name, inst2_name);

    // The UI sends a wire_type string from the selected row, but the row can
    // represent either side of the connection.  Declarations must follow the
    // driving side, so derive the declaration datatype from the selected output
    // port rather than trusting the caller-provided type.  If port metadata is
    // unavailable, keep the caller type as a compatibility fallback.
    std::string declaration_type = wire_type;
    std::string unpacked;
    const auto* mod1 = find_module(lookup, a.entry->module_name);
    const auto* mod2 = find_module(lookup, b.entry->module_name);
    auto choose_output_type = [&](const ModuleEntry* module, const std::string& port_name) {
        if (!module)
            return;
        const auto it = module->port_by_name.find(port_name);
        if (it == module->port_by_name.end())
            return;
        const auto& port = module->ports[it->second];
        if (port.direction == "output") {
            declaration_type = signal_decl_type_for_port(port);
            unpacked = port.unpacked_dimensions;
        }
    };
    choose_output_type(mod1, inst1_port);
    choose_output_type(mod2, inst2_port);

    Editor editor(analyzer);
    const auto first = editor.instance(*a.file, *a.entry);
    const auto second = editor.instance(*b.file, *b.entry);
    editor.connect(first, {{inst1_port, wire_name}}, ordered_ports(mod1));
    editor.connect(second, {{inst2_port, wire_name}}, ordered_ports(mod2));
    if (const auto* parent = module_around(*a.file, *a.entry))
        editor.declare(*a.file, *parent, wire_name, declaration_type, unpacked, {first, second});
    return workspace_edit_json(editor.edits());
} catch (const Refusal& refusal) {
    return error_json(refusal.reason);
}

std::string interface_disconnect_edit_json(const Analyzer& analyzer, const std::string& uri,
                                           const std::string& inst1_name,
                                           const std::string& inst2_name,
                                           const std::string& inst1_port,
                                           const std::string& inst2_port,
                                           const std::string& signal_name) try {
    auto files = collect_files(analyzer, uri);
    const auto lookup = build_design_lookup(files);
    const auto [a, b] = instance_pair(files, uri, inst1_name, inst2_name);
    Editor editor(analyzer);
    size_t disconnected = 0;
    const auto disconnect = [&](const FoundInstance& found, const std::string& port) {
        if (port.empty())
            return;
        const auto instance = editor.instance(*found.file, *found.entry);
        const auto ports = ordered_ports(find_module(lookup, found.entry->module_name));
        if (bare_port_name(editor.connected_to(instance, port, ports)) != signal_name)
            return;
        editor.connect(instance, {{port, ""}}, ports);
        ++disconnected;
    };
    disconnect(a, inst1_port);
    disconnect(b, inst2_port);
    if (const auto* parent = module_around(*a.file, *a.entry); parent && disconnected > 0)
        editor.remove_unused(*a.file, *parent, signal_name, disconnected);
    return workspace_edit_json(editor.edits());
} catch (const Refusal& refusal) {
    return error_json(refusal.reason);
}
