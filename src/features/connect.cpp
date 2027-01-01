#include "connect.hpp"
#include "../syntax_index_shared.hpp"
#include "../design_units.hpp"
#include "../port_order.hpp"
#include "../port_type.hpp"
#include "../project_names.hpp"
#include "../string_utils.hpp"
#include "instance_edit.hpp"
#include "syntax_edit.hpp"

#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace {

using instance_edit::Wanted;
using slang::syntax::MemberSyntax;
using slang::syntax::ModuleDeclarationSyntax;
using syntax_edit::Document;
using syntax_edit::Refusal;

using File = DesignUnits::File;
using Unit = DesignUnits::Unit;

/// An instance below a root of the hierarchy, and how it is reached.
struct ResolvedInst {
    std::string path; ///< hierarchical, as SystemVerilog writes it: top.u_mid.u_leaf
    const InstanceEntry* entry{nullptr};
    const Unit* parent{nullptr}; ///< the module that contains it, and so its file
    const Unit* module{nullptr}; ///< what it is an instance of; null when nothing declares that
};

/// A root and the instances below it, down to the one a path names.
struct Route {
    const Unit* root{nullptr};
    std::vector<ResolvedInst> steps;

    /// The module the last one is of.
    const Unit* end() const { return steps.empty() ? root : steps.back().module; }
    std::string path() const;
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

/// The design the file asked about is part of.
///
/// Everything that goes from a name to a module goes through here, and from here to
/// DesignUnits: what a list, a picker or an edit says of `fifo` is of the `fifo`
/// go-to-definition goes to from the file that writes the name.
class Design {
  public:
    Design(const Analyzer& analyzer, const std::string& uri) {
        // A command can arrive before didOpen is processed.
        auto state = analyzer.get_state(uri);
        if (!state)
            throw Refusal{"'" + basename_from_uri(uri) + "' is not open"};
        units_.emplace(analyzer, std::move(state));
        files_ = units_->files();
        std::ranges::stable_partition(files_, [&](const File& file) { return file.uri == uri; });
    }

    /// The file asked about, then the others.
    const std::vector<File>& files() const { return files_; }

    const Unit* find(const std::string& name) { return units_->find(name); }
    /// What @p instance, which @p file writes, is of.
    const Unit* module_of(const InstanceEntry& instance, const File& file) {
        return units_->find(instance.module_name, file);
    }

    /// The way to what @p path names.
    Route route(const std::string& path) {
        const auto names = names_of_path(path);
        if (names.empty())
            throw Refusal{"the hierarchy path is empty"};
        Route route{.root = find(names.front())};
        if (!route.root)
            throw Refusal{"root module '" + names.front() + "' not found"};
        for (const auto& name : std::span(names).subspan(1)) {
            const auto* parent = route.end();
            if (!parent)
                throw Refusal{"module '" + route.steps.back().entry->module_name + "' not found"};
            auto all = children(*parent, route.path());
            const auto it = std::ranges::find_if(
                all, [&](const ResolvedInst& inst) { return bare_port_name(inst.entry->instance_name) == name;
            });
            if (it == all.end())
                throw Refusal{"instance '" + path + "' not found"};
            route.steps.push_back(std::move(*it));
        }
        return route;
    }

    /// The instances of the module @p name below the roots.
    std::vector<ResolvedInst> instances_of(const std::string& name) {
        // Only what leads to one is expanded: the whole design may have millions.
        std::unordered_map<std::string_view, std::vector<std::string_view>> parents;
        for (const auto& file : files_)
            for (const auto& inst : file.index->instances)
                parents[inst.module_name].push_back(inst.parent_module);
        std::unordered_set<std::string_view> leads;
        for (std::vector<std::string_view> open{name}; !open.empty();) {
            const auto it = parents.find(open.back());
            open.pop_back();
            if (it != parents.end())
                for (const auto parent : it->second)
                    if (leads.insert(parent).second)
                        open.push_back(parent);
        }

        std::vector<ResolvedInst> out;
        std::vector<const ModuleEntry*> above;
        const auto expand = [&](auto& self, const Unit& unit, const std::string& path) -> void {
            // A module that is its own ancestor is listed but not expanded: by name
            // alone a recursive module (ended by a generate condition the index
            // cannot evaluate) instantiates itself forever.
            if (!leads.contains(unit.module->name) || std::ranges::count(above, unit.module))
                return;
            above.push_back(unit.module);
            for (auto& inst : children(unit, path)) {
                if (inst.module)
                    self(self, *inst.module, inst.path);
                if (inst.entry->module_name != name)
                    continue;
                if (out.size() == kMaxInstances)
                    throw Refusal{"'" + name + "' has more than " +
                                  std::to_string(kMaxInstances) + " instances"};
                out.push_back(std::move(inst));
            }
            above.pop_back();
        };
        for (const auto* root : roots())
            expand(expand, *root, syntax_edit::written_name(root->module->name));
        std::ranges::sort(out, {}, &ResolvedInst::path);
        return out;
    }

  private:
    static constexpr size_t kMaxInstances = 10000; ///< to choose one from

    /// The modules nothing instantiates.  A library, or a design that is its own
    /// ancestor, may have none: then all of them.
    std::vector<const Unit*> roots() {
        std::unordered_set<std::string_view> instantiated, seen;
        for (const auto& file : files_)
            for (const auto& inst : file.index->instances)
                instantiated.insert(inst.module_name);
        std::vector<const Unit*> all, top;
        for (const auto& file : files_)
            for (const auto& module : file.index->modules)
                if (module.enclosing.empty() && seen.insert(module.name).second)
                    if (const auto* unit = find(module.name)) {
                        all.push_back(unit);
                        if (!instantiated.contains(module.name))
                            top.push_back(unit);
                    }
        return top.empty() ? all : top;
    }

    /// The instances @p parent, which is at @p path, has.
    std::vector<ResolvedInst> children(const Unit& parent, const std::string& path) {
        auto& entries = instances_[parent.index.get()];
        if (entries.empty())
            for (const auto& inst : parent.index->instances)
                entries[inst.parent_module].push_back(&inst);
        std::vector<ResolvedInst> out;
        if (const auto it = entries.find(parent.module->name); it != entries.end())
            for (const auto* inst : it->second)
                out.push_back({.path = path + "." + syntax_edit::written_name(inst->instance_name),
                               .entry = inst,
                               .parent = &parent,
                               .module = module_of(*inst, parent)});
        return out;
    }

    /// The names in @p path.  An escaped one has dots of its own and ends at a space.
    static std::vector<std::string> names_of_path(std::string_view path) {
        std::vector<std::string> names;
        while (!path.empty()) {
            const bool escaped = path.front() == '\\';
            const auto end = std::min(path.find(escaped ? ' ' : '.'), path.size());
            if (const auto name = path.substr(escaped, end - escaped); !name.empty())
                names.emplace_back(name);
            path.remove_prefix(std::min(end + 1, path.size()));
        }
        return names;
    }

    std::optional<DesignUnits> units_;
    std::vector<File> files_;
    std::unordered_map<const SyntaxIndex*,
                       std::unordered_map<std::string_view, std::vector<const InstanceEntry*>>>
        instances_; ///< of a file, by the module that has them
};

/// The two ends of a connection, and the module both are below: the wire is in it.
struct Ends {
    std::vector<ResolvedInst> source, dest; ///< from the end up to an instance in `wired`
    const Unit* wired{nullptr};
};

static Ends ends_of(Design& design, const std::string& source_path, const std::string& dest_path) {
    const auto source = design.route(source_path), dest = design.route(dest_path);
    for (const auto& [route, path] : {std::pair(&source, &source_path), {&dest, &dest_path}})
        if (route->steps.empty())
            throw Refusal{"instance '" + *path + "' not found"};
    if (source.root != dest.root)
        throw Refusal{"no common ancestor found"};
    // The steps both share lead to the module; an end is never one of them.
    size_t shared = 0;
    while (shared + 1 < std::min(source.steps.size(), dest.steps.size()) &&
           source.steps[shared].path == dest.steps[shared].path)
        ++shared;
    const auto from_the_end = [&](const Route& route) {
        return std::vector<ResolvedInst>(route.steps.rbegin(), route.steps.rend() - shared);
    };
    return {from_the_end(source), from_the_end(dest), source.steps[shared].parent};
}

std::string Route::path() const {
    return steps.empty() ? syntax_edit::written_name(root->module->name) : steps.back().path;
}

/// The port of @p unit called @p name, or null: also when that is a parameter.
static const PortEntry* port_of(const Unit* unit, const std::string& name) {
    if (!unit)
        return nullptr;
    const auto it = unit->module->port_by_name.find(name);
    if (it == unit->module->port_by_name.end() || unit->module->ports[it->second].is_parameter())
        return nullptr;
    return &unit->module->ports[it->second];
}

static std::string decl_type_for_port(const PortEntry& port) {
    return port.decl_type.empty() ? port.type : port.decl_type;
}

/// Of a signal to connect to @p port, as the module of that says it.
static SignalType signal_type_for_port(const PortEntry& port) {
    // This is precomputed by SyntaxIndex from slang syntax node kinds.  Do not
    // infer net-vs-variable from textual prefixes here: `wire`, dimensions,
    // typedef names, and macros are source text, while the choice to generate a
    // variable bridge signal is a syntax fact.
    return {port.signal_type.empty() ? TypeText{decl_type_for_port(port), {}} : port.signal_type,
            port.unpacked_dimensions};
}

/// The signal @p connection names: `.clk(clk)` and `.clk`, but no expression.
static const std::string& connected_signal(const NamedPortConn& connection) {
    return connection.by_name ? connection.port_name : connection.signal_name;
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
/// member, its declarators, its type and the keyword of a net.
template <typename F>
static void for_each_signal_member(const ModuleDeclarationSyntax& module, F&& on) {
    for (const auto* member : module.members) {
        if (const auto* data = member->as_if<slang::syntax::DataDeclarationSyntax>())
            on(*member, data->declarators, *data->type, slang::parsing::Token{});
        else if (const auto* net = member->as_if<slang::syntax::NetDeclarationSyntax>())
            on(*member, net->declarators, *net->type, net->netType);
    }
}

/// The open buffer, or the file on disk read and parsed for this request.
static std::shared_ptr<const DocumentState> state_of(const Analyzer& analyzer, const File& file) {
    auto state = analyzer.get_state(file.uri);
    return state ? state : analyzer.parsed_file_sync(path_from_file_uri(file.canonical));
}

/// The types of the signals of a module, by name.
static std::unordered_map<std::string, std::string>
signal_types(const Analyzer& analyzer, const File& file, const std::string& module_name) {
    std::unordered_map<std::string, std::string> types;
    const auto state = state_of(analyzer, file);
    if (state && state->tree) {
        const auto& sm = state->tree->sourceManager();
        for (const auto* module : modules_named(*state->tree, module_name))
            for_each_signal_member(*module, [&](const auto&, const auto& declarators,
                                                const auto& type, const auto& net) {
                auto text = token_value_text(net);
                if (const auto written = render_declaration_type_text(sm, type); !written.empty())
                    text += (text.empty() ? "" : " ") + written;
                for (const auto* declarator : declarators)
                    types.emplace(declarator->name.valueText(),
                                  with_declarator_dimensions(sm, text, *declarator));
            });
    }
    for (const auto& module : file.index->modules)
        if (module.name == module_name)
            for (const auto& port : module.ports)
                types.emplace(port.name, decl_type_for_port(port));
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
        const File* file;
        const slang::syntax::HierarchicalInstanceSyntax* node;
        size_t offset; // of its name
    };

    Instance instance(const File& file, const InstanceEntry& entry) {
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

    /// @p inside, which @p module says, as the code around its @p instance does.
    SignalType outside(const Instance& instance, const ModuleEntry& module,
                       const SignalType& inside) {
        const auto& statement =
            instance.node->parent->as<slang::syntax::HierarchyInstantiationSyntax>();
        return OutsideInstance(module, statement.parameters, open(*instance.file).doc.sm)(inside);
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
    std::optional<int> declare(const File& file, const ModuleEntry& module,
                               const std::string& name, const std::string& type,
                               const std::string& unpacked, const std::vector<Instance>& users) {
        const auto& source = open(file);
        const auto& node = declaration_of(source, module);
        const std::set<std::string> names{std::string(bare_port_name(name))};
        OwnNames own(*source.state);
        if (std::ranges::any_of(users, [&](const Instance& user) {
                return user.file->uri == file.uri &&
                       own.declares(*names.begin(), source.doc.position(user.offset));
            }))
            return std::nullopt;
        const auto uses = [&](const MemberSyntax& member) {
            const auto range = source.doc.find(member);
            return syntax_edit::count_uses(member, names) > 0 ||
                   std::ranges::any_of(users, [&](const Instance& user) {
                       return user.file->uri == file.uri && range && range->contains(user.offset);
                   });
        };
        const auto line = type_for_decl(type) + " " + with_unpacked(name, unpacked) + ";";
        add(file, {syntax_edit::declare(source.doc, node, uses, {line})});
        return edits_.back().begin.first + 1;
    }

    void add_ports(const File& file, const ModuleEntry& module,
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
    void remove_unused(const File& file, const ModuleEntry& module, const std::string& name,
                       size_t disconnected) {
        const auto& source = open(file);
        const auto& doc = source.doc;
        const auto& node = declaration_of(source, module);
        const MemberSyntax* declaration = nullptr;
        for_each_signal_member(node, [&](const MemberSyntax& member, const auto& declarators,
                                         const auto&, const auto&) {
            if (declarators.size() == 1 && !declarators[0]->initializer &&
                declarators[0]->name.valueText() == name)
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

    const Source& open(const File& file) {
        if (const auto it = sources_.find(file.uri); it != sources_.end())
            return it->second;
        auto state = state_of(analyzer_, file);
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

    void add(const File& file, std::vector<syntax_edit::Edit> edits) {
        const auto& doc = open(file).doc;
        for (auto& edit : edits)
            edits_.push_back({file.uri, doc.position(edit.range.begin),
                              doc.position(edit.range.end), std::move(edit.text)});
    }

    const Analyzer& analyzer_;
    std::unordered_map<std::string, Source> sources_;
    std::vector<TextEdit> edits_;
};

/// The ports of @p unit in order, empty where that is not certain.
static std::vector<std::string> ordered_ports(const Unit* unit) {
    std::vector<std::string> names;
    if (unit && unit->module->port_order.status == PortOrderStatus::Known)
        for (const auto& slot : unit->module->port_order.slots)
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
    Design design(analyzer, uri);
    const auto [source_steps, dest_steps, wired_in] = ends_of(design, source_path, dest_path);
    const auto& src = source_steps.front();
    const auto& dst = dest_steps.front();
    const auto* sp = port_of(src.module, source_port);
    const auto* dp = port_of(dst.module, dest_port);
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
    Editor editor(analyzer);
    // What the signal is around each instance on the way from the port its type is of.
    std::map<const InstanceEntry*, SignalType> around;
    const auto wire_as = [&](const PortEntry& port, std::span<const ResolvedInst> way) {
        auto signal = signal_type_for_port(port);
        if (signal.type.empty())
            return;
        around.clear();
        for (const auto& inst : way) {
            signal = editor.outside(editor.instance(*inst.parent, *inst.entry),
                                    *inst.module->module, signal);
            around.emplace(inst.entry, signal);
        }
        r.wire_type = signal.type.text();
        r.wire_unpacked = signal.unpacked;
    };
    if (sp)
        wire_as(*sp, source_steps);
    else if (dp)
        wire_as(*dp, dest_steps);

    if (sp && dp && decl_type_for_port(*sp) != decl_type_for_port(*dp))
        r.warnings.push_back("type mismatch: source port '" + decl_type_for_port(*sp) + "' vs dest port '" + decl_type_for_port(*dp) + "' — using source type");
    const Unit& wired = *wired_in;
    r.lca_module = wired.module->name;
    const size_t needed_source_ports = source_steps.size() - 1;
    const size_t needed_dest_ports = dest_steps.size() - 1;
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
    const auto& [exported, steps] = !source_boundary_ports.empty()
                                        ? std::pair(source_boundary_ports, source_steps)
                                        : std::pair(dest_boundary_ports, dest_steps);
    if (!exported.empty())
        if (const auto* port = port_of(steps.front().parent, exported.front()))
            wire_as(*port, std::span(steps).subspan(1));

    struct InstanceEditGroup {
        Editor::Instance instance;
        const Unit* module{nullptr};
        std::vector<Wanted> wanted;
    };
    std::vector<InstanceEditGroup> instance_edit_groups;
    std::unordered_map<const InstanceEntry*, size_t> instance_group_of;

    struct PendingModulePortEdits {
        const Unit* module{nullptr};
        std::vector<ModulePortAddition> ports;
    };
    std::vector<PendingModulePortEdits> pending_module_ports;
    std::unordered_map<const ModuleEntry*, size_t> pending_module_port_of;

    auto add_step = [&](const ResolvedInst& inst, const std::string& port,
                        const std::string& signal, bool warn_override) {
        auto [it, inserted] = instance_group_of.emplace(inst.entry, instance_edit_groups.size());
        if (inserted)
            instance_edit_groups.push_back(
                {.instance = editor.instance(*inst.parent, *inst.entry), .module = inst.module});
        auto& group = instance_edit_groups[it->second];
        // A port that is still to be added has nothing connected to it.
        const auto old = port_of(inst.module, port)
                             ? editor.connected_to(group.instance, port, ordered_ports(group.module))
                             : std::string{};
        group.wanted.push_back({port, signal});
        if (!old.empty() && warn_override)
            r.warnings.push_back(inst.path + "." + port + " was connected to '" + old +
                                 "' — will override");
        r.preview.push_back(PreviewEdit{basename_from_uri(inst.parent->uri),
                                        inst.entry->start_line + 1,
                                        "connect " + inst.path + "." + port + "(" + signal + ")" +
                                            (old.empty() ? "" : " [overrides " + old + "]"),
                                        !old.empty()});
    };

    // Adds the port to its module, unless that has it.
    const auto add_port = [&](const Unit& unit, const std::string& direction,
                              const std::string& name, const std::string& reason,
                              const InstanceEntry* inside = nullptr) {
        const auto* module = unit.module;
        const auto& module_name = module->name;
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
        const auto [it, inserted] =
            pending_module_port_of.emplace(module, pending_module_ports.size());
        if (inserted)
            pending_module_ports.push_back({.module = &unit});
        auto& ports = pending_module_ports[it->second].ports;
        for (const auto& existing : ports) {
            if (existing.name != name)
                continue;
            if (existing.direction != direction)
                throw Refusal{"'" + name + "' cannot be an input and an output of '" +
                              module_name + "'"};
            return;
        }
        const auto known = around.find(inside);
        const auto type = known == around.end() ? r.wire_type : known->second.type.text();
        const auto unpacked = known == around.end() ? r.wire_unpacked : known->second.unpacked;
        ports.push_back({direction, type, name, unpacked});
        r.preview.push_back(PreviewEdit{basename_from_uri(unit.uri), 0,
                                        "add " + direction + " " + type + " " +
                                            with_unpacked(name, unpacked) + " to " +
                                            module_name + reason,
                                        false});
    };

    for (const auto* inst : {&src, &dst})
        if (!inst->module)
            throw Refusal{"module '" + inst->entry->module_name + "' not found"};
    if (!sp)
        add_port(*src.module, "output", source_port, " for " + src.path);
    if (!dp)
        add_port(*dst.module, "input", dest_port, " for " + dst.path);

    // Source side: export the selected leaf output upward through each ancestor
    // module port chosen by the user.  The final child-of-LCA instance connects
    // to the LCA-local bridge wire.
    for (size_t i = 0; i < source_steps.size(); ++i) {
        const auto& inst = source_steps[i];
        const std::string inst_port = (i == 0) ? source_port : source_boundary_ports[i - 1];
        const std::string signal = (i + 1 < source_steps.size()) ? source_boundary_ports[i]
                                                                 : wire_name;
        add_step(inst, inst_port, signal, i == 0);
        if (i + 1 < source_steps.size())
            add_port(*inst.parent, "output", source_boundary_ports[i], "", inst.entry);
    }

    // Destination side: import the LCA-local bridge wire downward through each
    // user-chosen ancestor input port until the selected leaf input is driven.
    for (size_t i = 0; i < dest_steps.size(); ++i) {
        const auto& inst = dest_steps[i];
        const std::string inst_port = (i == 0) ? dest_port : dest_boundary_ports[i - 1];
        const std::string signal = (i + 1 < dest_steps.size()) ? dest_boundary_ports[i]
                                                               : wire_name;
        add_step(inst, inst_port, signal, i == 0);
        if (i + 1 < dest_steps.size())
            add_port(*inst.parent, "input", dest_boundary_ports[i], "", inst.entry);
    }

    for (const auto& pending : pending_module_ports)
        editor.add_ports(*pending.module, *pending.module->module, pending.ports);

    std::vector<Editor::Instance> users;
    for (const auto& group : instance_edit_groups) {
        auto ports = ordered_ports(group.module);
        for (const auto& pending : pending_module_ports)
            if (group.module && pending.module->module == group.module->module && !ports.empty())
                for (const auto& port : pending.ports)
                    ports.push_back(port.name);
        editor.connect(group.instance, group.wanted, ports);
        users.push_back(group.instance);
    }

    if (const auto line = editor.declare(wired, *wired.module, wire_name, r.wire_type,
                                         r.wire_unpacked, users))
        r.preview.push_back(PreviewEdit{basename_from_uri(wired.uri), *line,
                                        "declare " + r.wire_type + " " +
                                            with_unpacked(wire_name, r.wire_unpacked) + " in " +
                                            r.lca_module,
                                        false});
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

static std::string module_ports_json(const ModuleEntry& module) {
    std::string out = "[";
    for (const auto& p : module.ports) {
        if (p.is_parameter())
            continue;
        if (out.size() > 1)
            out += ",";
        out += "{\"name\":" + q(p.name) + ",\"direction\":" + q(p.direction) +
               ",\"type\":" + q(decl_type_for_port(p)) + "}";
    }
    out += "]";
    return out;
}

struct FoundInstance {
    const File* file;
    const InstanceEntry* entry;
};

/// The instances called @p name, those of the file asked about first.
static std::vector<FoundInstance> instances_named(const Design& design, const std::string& name) {
    std::vector<FoundInstance> out;
    for (const auto& file : design.files())
        for (const auto& inst : file.index->instances)
            if (inst.instance_name == name)
                out.push_back({&file, &inst});
    return out;
}

/// The module of @p file whose text holds @p inst.
static const ModuleEntry* module_around(const File& file, const InstanceEntry& inst) {
    const ModuleEntry* found = nullptr;
    for (const auto& module : file.index->modules)
        if (module.name == inst.parent_module && (!found || module.line <= inst.line))
            found = &module;
    return found;
}

/// Two instances of one module, which a wire of that module can connect.
static std::pair<FoundInstance, FoundInstance> instance_pair(const Design& design,
                                                             const std::string& name1,
                                                             const std::string& name2) {
    const auto seconds = instances_named(design, name2);
    const auto firsts = instances_named(design, name1);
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

/// What a wizard shows of an instance, and of the module it is of.
static std::string instance_json(const ResolvedInst& inst) {
    return "{\"inst_name\":" + q(inst.entry->instance_name) +
           ",\"module_name\":" + q(inst.entry->module_name) +
           ",\"hierarchical_path\":" + q(inst.path) + "}";
}

std::string connect_module_json(const Analyzer& analyzer, const std::string& uri,
                                const std::string& name) try {
    Design design(analyzer, uri);
    const auto* unit = design.find(name);
    if (!unit)
        throw Refusal{"module '" + name + "' not found"};
    const auto instances = design.instances_of(name);
    if (instances.empty())
        throw Refusal{"no instances of '" + name + "' found"};
    return "{\"ports\":" + module_ports_json(*unit->module) +
           ",\"instances\":" + json_array(instances, instance_json) + "}";
} catch (const Refusal& refusal) {
    return error_json(refusal.reason);
}

std::string connect_route_json(const Analyzer& analyzer, const std::string& uri,
                               const std::string& source_path, const std::string& dest_path) try {
    Design design(analyzer, uri);
    const auto ends = ends_of(design, source_path, dest_path);
    const auto boundaries = [](const std::vector<ResolvedInst>& steps) {
        return json_array(std::span(steps).subspan(1), [](const ResolvedInst& inst) {
            return "{\"module_name\":" + q(inst.entry->module_name) +
                   ",\"hierarchical_path\":" + q(inst.path) + ",\"ports\":" +
                   (inst.module ? module_ports_json(*inst.module->module) : "[]") + "}";
        });
    };
    return "{\"source\":" + boundaries(ends.source) + ",\"dest\":" + boundaries(ends.dest) + "}";
} catch (const Refusal& refusal) {
    return error_json(refusal.reason);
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
    Design design(analyzer, uri);
    const auto [a, b] = instance_pair(design, inst1_name, inst2_name);
    const auto& inst1 = *a.entry;
    const auto& inst2 = *b.entry;
    auto types = signal_types(analyzer, *a.file, inst1.parent_module);
    const auto* mod1 = design.module_of(inst1, *a.file);
    const auto* mod2 = design.module_of(inst2, *b.file);
    if (!mod1 || !mod2)
        return error_json("module not found");

    std::map<std::string, std::string> port2_of;
    for (const auto& c : inst2.connections)
        port2_of[connected_signal(c)] = c.port_name;

    std::string out = "{\"inst1\":{\"name\":" + q(inst1_name) + ",\"ports\":" + module_ports_json(*mod1->module) +
                      "},\"inst2\":{\"name\":" + q(inst2_name) + ",\"ports\":" + module_ports_json(*mod2->module) +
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
                                  const std::string& inst_name) try {
    Design design(analyzer, uri);
    const auto found = instances_named(design, inst_name);
    if (found.empty())
        return error_json("instance '" + inst_name + "' not found");
    const auto& file = *found.front().file;
    const auto& inst = *found.front().entry;
    auto types = signal_types(analyzer, file, inst.parent_module);
    const auto* mod = design.module_of(inst, file);
    if (!mod)
        return error_json("module not found");

    std::map<std::string, std::string> signal_of;
    for (const auto& c : inst.connections)
        signal_of[c.port_name] = connected_signal(c);

    std::multimap<std::string, std::tuple<std::string, std::string, std::string, std::string>> others;
    for (const auto& other : file.index->instances) {
        if (other.instance_name == inst.instance_name || other.parent_module != inst.parent_module)
            continue;
        const auto* omod = design.module_of(other, file);
        for (const auto& c : other.connections) {
            std::string dir, typ;
            if (const auto* port = port_of(omod, c.port_name)) {
                dir = port->direction;
                typ = decl_type_for_port(*port);
            }
            others.emplace(connected_signal(c), std::make_tuple(other.instance_name, c.port_name, dir, typ));
        }
    }

    std::string out = "{\"inst\":{\"name\":" + q(inst_name) + "},\"rows\":[";
    bool first = true;
    for (const auto& p : mod->module->ports) {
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
} catch (const Refusal& refusal) {
    return error_json(refusal.reason);
}

std::string interface_connect_edit_json(const Analyzer& analyzer, const std::string& uri,
                                        const std::string& inst1_name,
                                        const std::string& inst2_name,
                                        const std::string& inst1_port,
                                        const std::string& inst2_port,
                                        const std::string& wire_name,
                                        const std::string& wire_type) try {
    check_new_name(wire_name);
    Design design(analyzer, uri);
    const auto [a, b] = instance_pair(design, inst1_name, inst2_name);

    // The UI sends a wire_type string from the selected row, but the row can
    // represent either side of the connection.  Declarations must follow the
    // driving side, so derive the declaration datatype from the selected output
    // port rather than trusting the caller-provided type.  If port metadata is
    // unavailable, keep the caller type as a compatibility fallback.
    std::string declaration_type = wire_type;
    std::string unpacked;
    const auto* mod1 = design.module_of(*a.entry, *a.file);
    const auto* mod2 = design.module_of(*b.entry, *b.file);
    Editor editor(analyzer);
    const auto first = editor.instance(*a.file, *a.entry);
    const auto second = editor.instance(*b.file, *b.entry);
    for (const auto& [unit, name, instance] :
         {std::tuple(mod1, &inst1_port, &first), {mod2, &inst2_port, &second}})
        if (const auto* port = port_of(unit, *name); port && port->direction == "output") {
            const auto signal =
                editor.outside(*instance, *unit->module, signal_type_for_port(*port));
            declaration_type = signal.type.text();
            unpacked = signal.unpacked;
        }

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
    Design design(analyzer, uri);
    const auto [a, b] = instance_pair(design, inst1_name, inst2_name);
    Editor editor(analyzer);
    size_t disconnected = 0;
    const auto disconnect = [&](const FoundInstance& found, const std::string& port) {
        if (port.empty())
            return;
        const auto instance = editor.instance(*found.file, *found.entry);
        const auto ports = ordered_ports(design.module_of(*found.entry, *found.file));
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
