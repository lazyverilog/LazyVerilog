#include "diagram_model.hpp"

#include "../dynamic_file_index.hpp"
#include "../module_facts.hpp"
#include "../port_order.hpp"
#include "../string_utils.hpp"
#include "../syntax_index_shared.hpp"

#include <slang/parsing/Token.h>
#include <slang/parsing/TokenKind.h>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

using namespace slang;
using namespace slang::syntax;
using slang::parsing::Token;
using slang::parsing::TokenKind;

namespace diagram {

int Module::root(int net) const {
    // Aliases never form a loop: ModuleReader checks before it links one.
    while (nets[size_t(net)].source >= 0)
        net = nets[size_t(net)].source;
    return net;
}

namespace {

std::string text_of(const Token& token) { return std::string(token.valueText()); }

/// The type of a declaration as Net::range and Net::bus have it.
struct TypeText {
    std::string range;
    bool bus{false};
    bool empty{true}; ///< nothing written
};

template <typename Dims> std::string dims_text(const Dims& dims) {
    std::string out;
    for (const auto* dim : dims)
        out += compact_text(*dim);
    return out;
}

TypeText type_text(const DataTypeSyntax& type) {
    TypeText out;
    if (const auto* implicit = type.as_if<ImplicitTypeSyntax>()) {
        out.range = dims_text(implicit->dimensions);
        out.bus = !out.range.empty();
        out.empty = out.range.empty() && !implicit->signing;
        return out;
    }
    out.empty = false;
    if (const auto* integer = type.as_if<IntegerTypeSyntax>()) {
        out.range = dims_text(integer->dimensions);
        const bool bit = type.kind == SyntaxKind::LogicType || type.kind == SyntaxKind::RegType ||
                         type.kind == SyntaxKind::BitType;
        if (!bit)
            out.range = ":" + text_of(integer->keyword) + out.range;
        out.bus = !out.range.empty();
    } else {
        std::string name;
        if (const auto* named = type.as_if<NamedTypeSyntax>())
            name = compact_text(*named->name);
        else if (const auto* record = type.as_if<StructUnionTypeSyntax>())
            name = text_of(record->keyword) + dims_text(record->dimensions);
        else if (const auto* list = type.as_if<EnumTypeSyntax>())
            name = "enum" + dims_text(list->dimensions);
        else
            name = compact_text(type);
        out.range = ":" + name;
        out.bus = type.kind != SyntaxKind::EventType;
    }
    return out;
}

TypeText with_dims(TypeText type, const DeclaratorSyntax& declarator) {
    const auto dims = dims_text(declarator.dimensions);
    type.range += dims;
    type.bus = type.bus || !dims.empty();
    return type;
}

PortDir port_dir(std::string_view direction) {
    if (direction == "input")
        return PortDir::In;
    if (direction == "output")
        return PortDir::Out;
    if (direction == "inout" || direction == "ref")
        return PortDir::InOut;
    return PortDir::Unknown;
}

PinDir pin_dir(PortDir dir) {
    switch (dir) {
        case PortDir::In: return PinDir::In;
        case PortDir::Out: return PinDir::Out;
        case PortDir::InOut: return PinDir::InOut;
        default: return PinDir::Unknown;
    }
}

struct PortFact {
    std::string name;
    PortDir dir{PortDir::Unknown};
    TypeText type;
    int line{0};
    bool is_interface{false};
    bool has_default{false};
    const ExpressionSyntax* inner{nullptr}; ///< of `.p(expr)` in an ANSI header
};

/// A module as the file that instantiates it sees it.
struct Child {
    std::string uri;
    int line{0};
    int col{0};
    bool is_interface{false};
    std::vector<PortFact> ports;
    PortOrder order;
    ModuleFacts facts;
    /// Ports handed to instances whole: {port, module, port of it}, or the
    /// place in a positional list.
    struct Link {
        std::string port, module, inner;
        int position{-1};
    };
    std::vector<Link> links;

    const PortFact* port(std::string_view name) const {
        const auto it = std::find_if(ports.begin(), ports.end(),
                                     [&](const auto& port) { return port.name == name; });
        return it == ports.end() ? nullptr : &*it;
    }
};

/// Finds modules and packages: this buffer first, then the other open ones,
/// then the project's index.
class Design {
public:
    Design(const Analyzer& analyzer, const DocumentState& state)
        : state_(state), sm_(state.tree->sourceManager()), orders_(*state.tree),
          path_(state.normalized_path), opened_(analyzer.opened_file_index_shards(state.uri)),
          project_(analyzer.project_index_snapshot()) {
        for (const auto* module : modules_of(*state.tree))
            own_.try_emplace(text_of(module->header->name), module);
    }

    static std::vector<const ModuleDeclarationSyntax*> modules_of(const SyntaxTree& tree) {
        struct Finder : SyntaxVisitor<Finder> {
            std::vector<const ModuleDeclarationSyntax*> found;
            void handle(const ModuleDeclarationSyntax& node) {
                found.push_back(&node);
                visitDefault(node); // nested modules
            }
            // Nothing below these declares a module.
            void handle(const ExpressionSyntax&) {}
            void handle(const StatementSyntax&) {}
            void handle(const ClassDeclarationSyntax&) {}
        } finder;
        tree.root().visit(finder);
        return std::move(finder.found);
    }

    const Child* find(const std::string& name) {
        const auto [it, added] = children_.try_emplace(name);
        if (!added)
            return it->second ? &*it->second : nullptr;
        // Not through `it`: reading ports asks for other names.
        auto child = load(name);
        auto& slot = children_[name];
        slot = std::move(child);
        return slot ? &*slot : nullptr;
    }

    /// What @p port of @p module is used as by its always blocks and by those
    /// of the instances it is handed to.
    uint8_t roles(const std::string& module, const std::string& port) {
        const auto& all = module_roles(module, 0);
        const auto it = all.find(port);
        return it == all.end() ? 0 : it->second;
    }

    bool is_interface(const std::string& name) {
        const auto* child = find(name);
        return child && child->is_interface;
    }

    /// Whether @p package declares @p name; nullopt when it is not indexed.
    std::optional<bool> package_has(const std::string& package, const std::string& name) {
        auto [it, added] = packages_.try_emplace(package);
        if (added)
            it->second = load_package(package);
        if (!it->second)
            return std::nullopt;
        return it->second->contains(name);
    }

    /// What a package declares under a name.
    struct PackageValue {
        std::string kind;      ///< of ValueEntry: variable, function, ..
        std::string signature; ///< of a subroutine
    };
    std::optional<PackageValue> package_value(const std::string& package,
                                              const std::string& name) {
        const auto [it, added] = package_values_.try_emplace({package, name});
        if (!added)
            return it->second;
        const auto look = [&](const SyntaxIndex& index) {
            if (!index.package_names.contains(package))
                return false;
            const auto found = index.package_value_by_scoped_name.find(
                package_scoped_key(package, name));
            if (found != index.package_value_by_scoped_name.end() &&
                found->second < index.values.size()) {
                const auto& value = index.values[found->second];
                it->second = PackageValue{value.kind, value.signature};
            }
            return true;
        };
        if (own_.contains(package)) {
            look(get_structural_index(state_));
            return it->second;
        }
        for (const auto& shard : *opened_)
            if (shard.index && look(*shard.index))
                return it->second;
        const auto* ref = project_->find_module(package, path_);
        if (ref && ref->shard)
            look(*ref->shard);
        return it->second;
    }

    /// Calls @p fn with the outer and inner name of each `.p(a)` port of a
    /// header without directions.
    template <typename Fn>
    static void for_each_renamed_port(const ModuleDeclarationSyntax& module, Fn&& fn) {
        const auto* list = module.header->ports
                               ? module.header->ports->as_if<NonAnsiPortListSyntax>()
                               : nullptr;
        if (!list)
            return;
        for (const auto* item : list->ports) {
            const auto* named = item->as_if<ExplicitNonAnsiPortSyntax>();
            const auto* inner =
                named && named->expr ? named->expr->as_if<PortReferenceSyntax>() : nullptr;
            if (inner && !inner->select && named->name.valueText() != inner->name.valueText())
                fn(named->name, inner->name);
        }
    }

    /// The ports of a module of this buffer.
    std::vector<PortFact> read_ports(const ModuleDeclarationSyntax& module) {
        std::vector<PortFact> out;
        if (const auto* ansi = module.header->ports
                                   ? module.header->ports->as_if<AnsiPortListSyntax>()
                                   : nullptr) {
            for (const auto* item : ansi->ports) {
                PortFact port;
                if (const auto* explicit_port = item->as_if<ExplicitAnsiPortSyntax>()) {
                    port.name = text_of(explicit_port->name);
                    port.line = line_of(explicit_port->name);
                    port.dir = explicit_port->direction || out.empty()
                                   ? port_dir(explicit_port->direction.valueText())
                                   : out.back().dir;
                    port.inner = explicit_port->expr;
                } else if (const auto* implicit = item->as_if<ImplicitAnsiPortSyntax>()) {
                    read_header(*implicit->header, port, out.empty() ? nullptr : &out.back());
                    port.type = with_dims(port.type, *implicit->declarator);
                    port.name = text_of(implicit->declarator->name);
                    port.line = line_of(implicit->declarator->name);
                    port.has_default = implicit->declarator->initializer != nullptr;
                }
                if (!port.name.empty())
                    out.push_back(std::move(port));
            }
        }
        for (const auto* member : module.members) {
            const auto* declaration = member->as_if<PortDeclarationSyntax>();
            if (!declaration)
                continue;
            PortFact base;
            read_header(*declaration->header, base, nullptr);
            for (const auto* declarator : declaration->declarators) {
                PortFact port = base;
                port.type = with_dims(base.type, *declarator);
                port.name = text_of(declarator->name);
                port.line = line_of(declarator->name);
                if (!port.name.empty())
                    out.push_back(std::move(port));
            }
        }
        return out;
    }

    int line_of(const Token& token) const { return token_pos_line1_col0(sm_, token).first; }

    const PortOrderReader& orders() const { return orders_; }

private:
    void read_header(const PortHeaderSyntax& header, PortFact& port, const PortFact* previous) {
        if (const auto* interface = header.as_if<InterfacePortHeaderSyntax>()) {
            port.is_interface = true;
            port.dir = PortDir::InOut;
            port.type = {":" + interface_port_type_text(*interface), true, false};
            return;
        }
        Token direction;
        const DataTypeSyntax* type = nullptr;
        if (const auto* variable = header.as_if<VariablePortHeaderSyntax>()) {
            direction = variable->direction;
            type = variable->dataType;
        } else if (const auto* net = header.as_if<NetPortHeaderSyntax>()) {
            direction = net->direction;
            type = net->dataType;
        }
        if (type)
            port.type = type_text(*type);
        const auto* named = type ? type->as_if<NamedTypeSyntax>() : nullptr;
        const auto* simple = named ? named->name->as_if<IdentifierNameSyntax>() : nullptr;
        finish_header(port, direction.valueText(), simple ? text_of(simple->identifier) : "",
                      previous);
    }

    /// A port without a direction has the one before it, unless its type is an
    /// interface.  @p named is that type when it is just a name.
    void finish_header(PortFact& port, std::string_view direction, const std::string& named,
                       const PortFact* previous) {
        if (!direction.empty()) {
            port.dir = port_dir(direction);
        } else if (!named.empty() && is_interface(named)) {
            port.is_interface = true;
            port.dir = PortDir::InOut;
        } else if (!named.empty() && !is_type(named)) {
            port.dir = PortDir::Unknown; // an interface that is not indexed, or a type
        } else {
            port.dir = previous ? previous->dir : PortDir::InOut;
            if (previous && port.type.empty) {
                port.type = previous->type;
                port.is_interface = previous->is_interface;
            }
        }
    }

    bool is_type(const std::string& name) {
        if (!types_) {
            types_.emplace();
            struct Finder : SyntaxVisitor<Finder> {
                std::unordered_set<std::string>& out;
                explicit Finder(std::unordered_set<std::string>& out) : out(out) {}
                void handle(const TypedefDeclarationSyntax& node) { out.insert(text_of(node.name)); }
                void handle(const TypeAssignmentSyntax& node) { out.insert(text_of(node.name)); }
                void handle(const ExpressionSyntax&) {}
                void handle(const StatementSyntax&) {}
            } finder(*types_);
            state_.tree->root().visit(finder);
            const auto add = [&](const SyntaxIndex& index) {
                for (const auto& entry : index.typedefs)
                    types_->insert(entry.name);
            };
            for (const auto& shard : *opened_)
                if (shard.index)
                    add(*shard.index);
            for (const auto& shard : project_->shards)
                if (shard.index)
                    add(*shard.index);
        }
        return types_->contains(name);
    }

    std::optional<Child> load(const std::string& name) {
        if (const auto it = own_.find(name); it != own_.end()) {
            const auto& module = *it->second;
            if (module.kind == SyntaxKind::PackageDeclaration)
                return std::nullopt;
            Child child;
            const auto [line, col] = token_pos_line1_col0(sm_, module.header->name);
            child.uri = uri_from_source_location(sm_, module.header->name.location());
            child.line = line;
            child.col = col;
            child.is_interface = module.kind == SyntaxKind::InterfaceDeclaration;
            child.order = orders_.read(module);
            child.facts = read_module_facts(module);
            // Before the ports: a port may name this very module as its type.
            children_[name] = child;
            child.ports = read_ports(module);
            // `module m (.p(a)); input a;`: outside, the port is p.
            std::unordered_map<std::string, std::string> outside;
            for_each_renamed_port(module, [&](const Token& outer, const Token& inner) {
                outside.try_emplace(text_of(inner), text_of(outer));
            });
            const auto rename = [&](std::string& name) {
                if (const auto it = outside.find(name); it != outside.end())
                    name = it->second;
            };
            for (auto& port : child.ports)
                rename(port.name);
            for (auto& edge : child.facts.edges)
                rename(edge.port);
            for (auto& hand_over : child.facts.handed_over) {
                if (hand_over.position >= 0) {
                    auto port = hand_over.port;
                    rename(port);
                    child.links.push_back({port, hand_over.module, {}, hand_over.position});
                } else {
                    const auto inner = hand_over.port;
                    auto port = inner;
                    rename(port);
                    child.links.push_back({port, hand_over.module, inner});
                }
            }
            for (auto* name : {&child.facts.chain_in, &child.facts.chain_out,
                               &child.facts.chain_clock})
                rename(*name);
            add_defaults(child);
            for_each_module_item(module.members, [&](const MemberSyntax& member, bool) {
                const auto* statement = member.as_if<HierarchyInstantiationSyntax>();
                if (!statement)
                    return;
                for (const auto* instance : statement->instances)
                    for (const auto* connection : instance->connections)
                        if (const auto* named = connection->as_if<NamedPortConnectionSyntax>())
                            if (const auto signal =
                                    plain_identifier(connection_expression(named->expr));
                                !signal.empty()) {
                                std::string port(signal);
                                rename(port);
                                child.links.push_back(
                                    {port, text_of(statement->type), text_of(named->name)});
                            }
            });
            return child;
        }
        for (const auto& shard : *opened_) {
            if (!shard.index)
                continue;
            const auto it = shard.index->module_by_name.find(name);
            if (it != shard.index->module_by_name.end() &&
                it->second < shard.index->modules.size() &&
                !shard.index->package_names.contains(name))
                return from_index(*shard.index, shard.index->modules[it->second], shard.uri);
        }
        const auto* ref = project_->find_module(name, path_);
        if (!ref || !ref->shard || ref->module_index >= ref->shard->modules.size() ||
            ref->shard->package_names.contains(name))
            return std::nullopt;
        const auto& path = project_->module_path(*ref);
        return from_index(*ref->shard, ref->shard->modules[ref->module_index],
                          path.empty() ? std::string{} : uri_from_path(path));
    }

    Child from_index(const SyntaxIndex& index, const ModuleEntry& entry, const std::string& uri) {
        Child child;
        child.uri = index.source_uri(entry.file_id);
        if (child.uri.empty())
            child.uri = uri;
        child.line = entry.line;
        child.col = entry.col;
        child.is_interface = index.interface_names.contains(entry.name);
        child.order = entry.port_order;
        child.facts = entry.facts;
        for (const auto& hand_over : entry.facts.handed_over)
            child.links.push_back({hand_over.port, hand_over.module,
                                   hand_over.position < 0 ? hand_over.port : std::string{},
                                   hand_over.position});
        for (const auto& port : entry.ports) {
            if (port.direction == "parameter" || port.direction == "localparam")
                continue;
            PortFact fact;
            fact.name = port.name;
            fact.line = port.line;
            // `bus_if.master`: only an interface port has a dot outside `::`.
            const auto head = port.type.substr(0, port.type.find_first_of("[ "));
            fact.type.empty = port.type.empty() || port.type.starts_with('[');
            const bool plain_name = !fact.type.empty && head.find("::") == std::string::npos &&
                                    !is_builtin_type(head);
            if (port.direction == "unknown" && head.find('.') != std::string::npos) {
                fact.dir = PortDir::InOut;
                fact.is_interface = true;
            } else {
                finish_header(fact, port.direction == "unknown" ? "" : port.direction,
                              plain_name ? head : "",
                              child.ports.empty() ? nullptr : &child.ports.back());
            }
            child.ports.push_back(std::move(fact));
        }
        add_defaults(child);
        auto& by_parent = instances_[&index];
        if (by_parent.empty())
            for (const auto& instance : index.instances)
                by_parent[instance.parent_module].push_back(&instance);
        if (const auto it = by_parent.find(entry.name); it != by_parent.end())
            for (const auto* instance : it->second)
                for (const auto& connection : instance->connections)
                    if (!connection.signal_name.empty())
                        child.links.push_back({connection.signal_name, instance->module_name,
                                               connection.port_name});
        return child;
    }

    static bool is_builtin_type(std::string_view word) {
        static const std::set<std::string_view> words{
            "logic", "reg",  "bit",     "wire",    "byte",     "shortint", "int",    "longint",
            "integer", "time", "real",  "realtime", "shortreal", "string", "signed", "unsigned",
            "struct", "union", "enum",  "event",   "chandle",  "var",      "tri",    "interface",
            "type"};
        return words.contains(word) || word.starts_with("type(") || word.starts_with("enum{") ||
               word.starts_with("struct{");
    }

    static void add_defaults(Child& child) {
        for (const auto& slot : child.order.slots)
            for (auto& port : child.ports)
                if (slot.has_default && port.name == bare_port_name(slot.name))
                    port.has_default = true;
    }

    const std::unordered_map<std::string, uint8_t>& module_roles(const std::string& name,
                                                                 int depth) {
        const auto [it, added] = roles_.try_emplace(name);
        if (!added || depth > 64)
            return it->second; // a module that contains itself adds nothing new
        std::unordered_map<std::string, uint8_t> out;
        if (const auto* child = find(name)) {
            for (const auto& edge : child->facts.edges)
                out[edge.port] |= edge.roles;
            for (const auto& link : child->links) {
                if (!child->port(link.port))
                    continue;
                auto inner = link.inner;
                if (link.position >= 0) {
                    const auto* target = find(link.module);
                    if (!target || target->order.status != PortOrderStatus::Known ||
                        size_t(link.position) >= target->order.slots.size())
                        continue;
                    inner = bare_port_name(target->order.slots[size_t(link.position)].name);
                }
                const auto& below = module_roles(link.module, depth + 1);
                if (const auto role = below.find(inner); role != below.end())
                    out[link.port] |= role->second;
            }
        }
        return roles_[name] = std::move(out);
    }

    std::optional<std::unordered_set<std::string>> load_package(const std::string& name) {
        std::unordered_set<std::string> out;
        const auto add = [&](const SyntaxIndex& index) {
            const auto it = index.package_symbols.find(name);
            if (it == index.package_symbols.end())
                return false;
            out.insert(it->second.begin(), it->second.end());
            for (const auto& entry : index.typedefs)
                if (entry.parent_scope == name)
                    for (const auto& member : entry.enum_members)
                        out.insert(member.name);
            return true;
        };
        if (own_.contains(name)) {
            add(get_structural_index(state_));
            return out;
        }
        for (const auto& shard : *opened_)
            if (shard.index && add(*shard.index))
                return out;
        const auto* ref = project_->find_module(name, path_);
        if (ref && ref->shard && add(*ref->shard))
            return out;
        return std::nullopt;
    }

    const DocumentState& state_;
    const SourceManager& sm_;
    PortOrderReader orders_;
    std::string path_;
    std::shared_ptr<const std::vector<OpenIndexShard>> opened_;
    std::shared_ptr<const ProjectIndexSnapshot> project_;
    std::unordered_map<std::string, const ModuleDeclarationSyntax*> own_;
    std::map<std::string, std::optional<Child>> children_;
    std::map<std::string, std::unordered_map<std::string, uint8_t>> roles_;
    std::map<std::string, std::optional<std::unordered_set<std::string>>> packages_;
    std::map<std::pair<std::string, std::string>, std::optional<PackageValue>> package_values_;
    std::unordered_map<const SyntaxIndex*,
                       std::unordered_map<std::string, std::vector<const InstanceEntry*>>>
        instances_;
    std::optional<std::unordered_set<std::string>> types_;
};

struct Scope;

struct Symbol {
    /// Outside: a signal that is no net of this module.  Other: a constant, a
    /// type, a local variable.
    enum class Kind : uint8_t { Net, Instance, Generate, Subroutine, Foreign, Let, Outside, Other };
    Kind kind{Kind::Other};
    int index{-1}; ///< net or block
    const Scope* scope{nullptr}; ///< where it is declared
    const FunctionDeclarationSyntax* subroutine{nullptr};
    const FunctionPrototypeSyntax* prototype{nullptr}; ///< Foreign: an imported C function
    const LetDeclarationSyntax* let{nullptr};
    /// Generate: the block of that name, or one for each branch that has it.
    std::vector<const Scope*> branches{};
    const ExpressionSyntax* value{nullptr}; ///< of a `localparam`
};

struct Scope {
    const Scope* parent{nullptr};
    std::string prefix;  ///< `g_lane.`
    std::string context; ///< Block::context of what is declared here
    std::unordered_map<std::string_view, Symbol> names;
    const LoopGenerateSyntax* loop{nullptr}; ///< whose body this is
    const CaseGenerateSyntax* choice{nullptr};   ///< the `case` this is a branch of
    const ExpressionSyntax* condition{nullptr}; ///< of the `if` this is a branch of
    bool holds{true}; ///< false: the `else`
    bool passing{false}; ///< of a statement: gone once that is read
};

// ── Subscripts ───────────────────────────────────────────────────────────────

/// `2*i + N - 1`: a sum of names, each taken some number of times.
struct Sum {
    int64_t number{0};
    std::map<std::string, int64_t> names;

    void add(const Sum& other, int64_t times) {
        number += other.number * times;
        for (const auto& [name, count] : other.names)
            if ((names[name] += count * times) == 0)
                names.erase(name);
    }
    Sum minus(const Sum& other) const {
        Sum out = *this;
        out.add(other, -1);
        return out;
    }
    bool sane() const {
        const auto small = [](int64_t value) { return value > -(1LL << 31) && value < (1LL << 31); };
        return small(number) && names.size() < 16 &&
               std::all_of(names.begin(), names.end(),
                           [&](const auto& name) { return small(name.second); });
    }
};

/// What a subscript may be, from the source alone.
struct Subscript {
    Sum low, high;     ///< the same, but for a range and `A ? 1 : 0`
    bool known{true};
    bool loops{false}; ///< takes the variable of a loop
};

/// Tells whether two subscripts can be the same element.  The numbers of the
/// loops are followed; a parameter is a name without a value.
class SubscriptReader {
public:
    /// @p own is where the array is declared: loops around that number the
    /// arrays, not the elements of one.  @p budget is how many steps the module
    /// has left, for constants made of constants; without any, nothing meets.
    SubscriptReader(const Scope* own, int& budget) : own_(own), budget_(budget) {}

    /// Whether a reader is to be told that @p a and @p b may be one: not when
    /// they cannot be, nor when only the value of a parameter would tell.
    bool may_meet(const SelectorSyntax& a, const Scope& at, const SelectorSyntax& b,
                  const Scope& bt) {
        // Both uses are there, so what the branches around them ask for is so.
        facts_.clear();
        if (cases_differ(at, bt) || !assume_branches(at) || !assume_branches(bt))
            return false;
        return meet(a, at, b, bt);
    }

private:
    /// may_meet() with facts_; a condition without a value is tried both ways.
    bool meet(const SelectorSyntax& a, const Scope& at, const SelectorSyntax& b, const Scope& bt,
              int depth = 0) {
        open_.reset();
        if (!compare(a, at, b, bt) || budget_ < 0)
            return false;
        if (!open_ || depth == 3)
            return true;
        const auto key = *open_;
        const auto facts = facts_;
        for (const bool holds : {true, false}) {
            facts_[key] = holds;
            const bool found = meet(a, at, b, bt, depth + 1);
            facts_ = facts;
            if (found)
                return true;
        }
        return false;
    }

    bool compare(const SelectorSyntax& a, const Scope& at, const SelectorSyntax& b,
                 const Scope& bt) {
        const auto one = all_of(a, at), other = all_of(b, bt);
        if ((one && one->empty()) || (other && other->empty()))
            return false; // not there at all
        if (one && other) {
            for (const auto& [low, high] : *one)
                for (const auto& [first, last] : *other)
                    if (low <= last && first <= high)
                        return true;
            return false;
        }
        const auto x = read(a, at), y = read(b, bt);
        if (!x.known || !y.known)
            return false;
        if (!x.loops && !y.loops) {
            const auto low = x.low.minus(y.low), high = x.high.minus(y.high);
            return is_number(low) && is_number(high) && low.number == 0 && high.number == 0;
        }
        if (strides_miss(x, y))
            return false;
        bool compared = false;
        const auto below = [&](const Subscript& p, const Scope& ps, const Subscript& q,
                               const Scope& qs) {
            for (const auto& top : ends(p.high, ps, true))
                for (const auto& bottom : ends(q.low, qs, false)) {
                    const auto gap = top.minus(bottom);
                    compared = compared || is_number(gap);
                    if (is_number(gap) && gap.number < 0)
                        return true;
                }
            return false;
        };
        if (below(x, at, y, bt) || below(y, bt, x, at))
            return false;
        return compared || (x.loops && y.loops);
    }

    static bool is_number(const Sum& sum) { return sum.names.empty(); }

    static std::string key_of(const Scope& scope) {
        return "#" + std::to_string(reinterpret_cast<uintptr_t>(&scope));
    }

    bool is_fixed(const Scope& loop) const {
        for (const auto* scope = own_; scope; scope = scope->parent)
            if (scope == &loop)
                return true;
        return false;
    }

    static Subscript unknown() { return {.known = false}; }

    Subscript read(const SelectorSyntax& selector, const Scope& scope) {
        if (const auto* bit = selector.as_if<BitSelectSyntax>())
            return read(*bit->expr, scope);
        const auto* range = selector.as_if<RangeSelectSyntax>();
        if (!range)
            return unknown();
        auto left = read(*range->left, scope);
        auto right = read(*range->right, scope);
        if (!left.known || !right.known)
            return unknown();
        left.loops = left.loops || right.loops;
        if (range->kind == SyntaxKind::AscendingRangeSelect) {
            left.high.add(right.high, 1);
            left.high.number -= 1;
        } else if (range->kind == SyntaxKind::DescendingRangeSelect) {
            left.low.add(right.high, -1);
            left.low.number += 1;
        } else {
            const auto width = right.low.minus(left.high);
            if (!is_number(width))
                return unknown();
            if (width.number >= 0)
                left.high = right.high;
            else
                left.low = right.low;
        }
        return left;
    }

    Subscript read(const ExpressionSyntax& written, const Scope& scope, int depth = 0) {
        const auto* expr = strip_parens(&written);
        if (depth > 12 || --budget_ < 0)
            return unknown();
        if (const auto value = number_value(*expr))
            return {.low = {.number = *value}, .high = {.number = *value}};
        if (const auto* name = expr->as_if<IdentifierNameSyntax>())
            return read_name(name->identifier.valueText(), scope, depth);
        if (const auto* choice = expr->as_if<ConditionalExpressionSyntax>()) {
            if (const auto way = decided(*choice->predicate, scope, depth))
                return read(*way ? *choice->left : *choice->right, scope, depth + 1);
            auto a = read(*choice->left, scope, depth + 1);
            const auto b = read(*choice->right, scope, depth + 1);
            if (!a.known || !b.known)
                return unknown();
            const auto low = a.low.minus(b.low), high = a.high.minus(b.high);
            if (!is_number(low) || !is_number(high))
                return unknown();
            a.low.number -= std::max<int64_t>(low.number, 0);
            a.high.number -= std::min<int64_t>(high.number, 0);
            return a;
        }
        if (const auto* binary = expr->as_if<BinaryExpressionSyntax>()) {
            const bool plus = expr->kind == SyntaxKind::AddExpression;
            const bool minus = expr->kind == SyntaxKind::SubtractExpression;
            const bool times = expr->kind == SyntaxKind::MultiplyExpression;
            if (plus || minus || times) {
                auto a = read(*binary->left, scope, depth + 1);
                auto b = read(*binary->right, scope, depth + 1);
                if (!a.known || !b.known)
                    return unknown();
                if (times)
                    return product(a, b);
                Subscript out{.low = a.low, .high = a.high, .loops = a.loops || b.loops};
                out.low.add(plus ? b.low : b.high, plus ? 1 : -1);
                out.high.add(plus ? b.high : b.low, plus ? 1 : -1);
                return checked(out);
            }
        }
        // `$clog2(N)`: a constant without a value, unless a loop is in it.
        const auto key = constant_key(*expr, scope, depth);
        return key ? named(*key) : unknown();
    }

    /// @p expr as text that is the same for the same value; none when a loop
    /// changes it.
    std::optional<std::string> constant_key(const ExpressionSyntax& expr, const Scope& scope,
                                            int depth) {
        struct Names : SyntaxVisitor<Names> {
            std::vector<std::string_view> found;
            void handle(const BinaryExpressionSyntax& node) { visit_operands(node, *this); }
            void handle(const IdentifierNameSyntax& node) {
                found.push_back(node.identifier.valueText());
            }
        } names;
        if (--budget_ < 0)
            return std::nullopt;
        expr.visit(names);
        auto key = compact_text(expr);
        for (const auto name : names.found) {
            const auto part = read_name(name, scope, depth + 1);
            if (!part.known || part.loops)
                return std::nullopt;
            for (const auto* at = &scope; at; at = at->parent)
                if (at->names.contains(name)) {
                    key += key_of(*at);
                    break;
                }
        }
        return key;
    }

    /// Takes as given that @p written is @p holds; false: it is known not to be.
    bool assume(const ExpressionSyntax& written, bool holds, const Scope& scope, int depth = 0) {
        const auto* expr = strip_parens(&written);
        if (depth > 12)
            return true;
        if (expr->kind == SyntaxKind::UnaryLogicalNotExpression)
            return assume(*expr->as<PrefixUnaryExpressionSyntax>().operand, !holds, scope,
                          depth + 1);
        if (expr->kind == (holds ? SyntaxKind::LogicalAndExpression
                                 : SyntaxKind::LogicalOrExpression)) {
            const auto& both = expr->as<BinaryExpressionSyntax>();
            if (!assume(*both.left, holds, scope, depth + 1) ||
                !assume(*both.right, holds, scope, depth + 1))
                return false;
        }
        const auto key = constant_key(*expr, scope, 0);
        return !key || facts_.try_emplace(*key, holds).first->second == holds;
    }

    /// The same for all branches around @p scope.
    bool assume_branches(const Scope& scope) {
        for (const auto* at = &scope; at; at = at->parent)
            if (at->condition && !assume(*at->condition, at->holds, *at->parent))
                return false;
        return true;
    }

    /// The way `A ? .. : ..` goes where the subscripts are used.
    std::optional<bool> decided(const ConditionalPredicateSyntax& predicate, const Scope& scope,
                                int depth) {
        if (predicate.conditions.size() != 1)
            return std::nullopt;
        const auto* expr = strip_parens(predicate.conditions[0]->expr);
        bool holds = true;
        for (; expr->kind == SyntaxKind::UnaryLogicalNotExpression; holds = !holds)
            expr = strip_parens(expr->as<PrefixUnaryExpressionSyntax>().operand);
        const auto key = constant_key(*expr, scope, depth);
        const auto fact = key ? facts_.find(*key) : facts_.end();
        if (fact == facts_.end()) {
            if (key)
                open_ = key;
            return std::nullopt;
        }
        return fact->second == holds;
    }

    static Subscript named(const std::string& name) {
        return {.low = {.names = {{name, 1}}}, .high = {.names = {{name, 1}}}};
    }
    static Subscript checked(Subscript value) {
        return value.low.sane() && value.high.sane() ? value : unknown();
    }

    Subscript product(const Subscript& a, const Subscript& b) {
        const auto is_plain = [](const Subscript& value) {
            return is_number(value.low) && is_number(value.high) &&
                   value.low.number == value.high.number;
        };
        if (!is_plain(a) && !is_plain(b)) {
            // `i*WIDTH` goes up with the loop, by steps that are not known.
            if (a.loops == b.loops)
                return unknown();
            auto out = named("*" + std::to_string(++products_)); // equal to no other
            out.loops = true;
            return out;
        }
        const auto& value = is_plain(b) ? a : b;
        const auto times = (is_plain(b) ? b : a).low.number;
        Subscript out{.loops = value.loops && times != 0};
        out.low.add(times < 0 ? value.high : value.low, times);
        out.high.add(times < 0 ? value.low : value.high, times);
        return checked(out);
    }

    Subscript read_name(std::string_view name, const Scope& from, int depth) {
        for (const auto* scope = &from; scope; scope = scope->parent) {
            const auto symbol = scope->names.find(name);
            if (symbol == scope->names.end())
                continue;
            if (scope->loop && scope->loop->identifier.valueText() == name) {
                auto out = named(key_of(*scope));
                out.loops = !is_fixed(*scope);
                if (out.loops)
                    loops_[key_of(*scope)] = scope;
                return out;
            }
            if (symbol->second.value && depth < 12)
                return read(*symbol->second.value, *scope, depth + 1);
            return named(std::string(name) + key_of(*scope));
        }
        return named(std::string(name));
    }

    /// `2*i` and `2*j + 1`: steps of two from places one apart.
    bool strides_miss(const Subscript& a, const Subscript& b) {
        int64_t step = 0;
        Sum rest;
        for (const auto* side : {&a, &b}) {
            if (const auto width = side->high.minus(side->low);
                !is_number(width) || width.number != 0)
                return false;
            Sum fixed = side->low;
            for (const auto& [name, count] : side->low.names) {
                const auto loop = loops_.find(name);
                if (loop == loops_.end())
                    continue;
                const auto [first, by] = start_of(*loop->second);
                if (!by || !first.known)
                    return false;
                step = std::gcd(step, count * by);
                fixed.names.erase(name);
                fixed.add(first.low, count);
            }
            rest.add(fixed, side == &a ? 1 : -1);
        }
        return is_number(rest) && step != 0 && rest.number % step != 0;
    }

    /// Where a loop starts and how far each round goes; 0: not known.
    std::pair<Subscript, int64_t> start_of(const Scope& scope) {
        const auto& loop = *scope.loop;
        auto first = read(*loop.initialExpr, *scope.parent);
        if (first.loops || first.low.minus(first.high).number != 0)
            first.known = false;
        const auto kind = loop.iterationExpr->kind;
        if (kind == SyntaxKind::PostincrementExpression ||
            kind == SyntaxKind::UnaryPreincrementExpression)
            return {first, 1};
        if (kind == SyntaxKind::PostdecrementExpression ||
            kind == SyntaxKind::UnaryPredecrementExpression)
            return {first, -1};
        const auto* step = loop.iterationExpr->as_if<BinaryExpressionSyntax>();
        if (!step)
            return {first, 0};
        const auto by = read(*step->right, scope);
        if (!by.known)
            return {first, 0};
        auto change = by.low;
        if (kind == SyntaxKind::AssignmentExpression)
            change.add({.names = {{key_of(scope), 1}}}, -1);
        else if (kind == SyntaxKind::SubtractAssignmentExpression)
            change.number = -change.number;
        else if (kind != SyntaxKind::AddAssignmentExpression)
            return {first, 0};
        return {first, is_number(change) ? change.number : 0};
    }

    struct Limits {
        std::vector<Sum> low, high;
    };

    /// `i < N` or `i != 0`, or that it is not so, as limits of the loop @p key.
    void limit(const ExpressionSyntax& written, bool holds, const Scope& scope,
               const std::string& key, Limits& out, int depth = 0) {
        const auto* expr = strip_parens(&written);
        if (depth > 12)
            return;
        if (expr->kind == SyntaxKind::UnaryLogicalNotExpression) {
            limit(*expr->as<PrefixUnaryExpressionSyntax>().operand, !holds, scope, key, out, depth + 1);
            return;
        }
        const auto* binary = expr->as_if<BinaryExpressionSyntax>();
        if (!binary)
            return;
        if (expr->kind == (holds ? SyntaxKind::LogicalAndExpression
                                 : SyntaxKind::LogicalOrExpression)) {
            limit(*binary->left, holds, scope, key, out, depth + 1);
            limit(*binary->right, holds, scope, key, out, depth + 1);
            return;
        }
        enum { Less, LessEqual, Greater, GreaterEqual, Equal, Differs } is;
        switch (expr->kind) {
            case SyntaxKind::LessThanExpression: is = holds ? Less : GreaterEqual; break;
            case SyntaxKind::LessThanEqualExpression: is = holds ? LessEqual : Greater; break;
            case SyntaxKind::GreaterThanExpression: is = holds ? Greater : LessEqual; break;
            case SyntaxKind::GreaterThanEqualExpression: is = holds ? GreaterEqual : Less; break;
            case SyntaxKind::EqualityExpression: is = holds ? Equal : Differs; break;
            case SyntaxKind::InequalityExpression: is = holds ? Differs : Equal; break;
            default: return;
        }
        const auto left = read(*binary->left, scope), right = read(*binary->right, scope);
        if (!left.known || !right.known)
            return;
        // `i - rest`, or `rest - i`.
        auto low = right.low.minus(left.high), high = right.high.minus(left.low);
        const auto count = low.names.contains(key) ? low.names[key] : 0;
        if ((count != 1 && count != -1) || !high.names.contains(key) || high.names[key] != count)
            return;
        low.names.erase(key);
        high.names.erase(key);
        if (count == 1) { // `rest < i`: turned round
            std::swap(low, high);
            low = Sum{}.minus(low);
            high = Sum{}.minus(high);
            is = is == Less           ? Greater
                 : is == LessEqual    ? GreaterEqual
                 : is == Greater      ? Less
                 : is == GreaterEqual ? LessEqual
                                      : is;
        }
        const auto moved = [](Sum sum, int by) {
            sum.number += by;
            return sum;
        };
        if (is == Less || is == LessEqual || is == Equal)
            out.high.push_back(moved(high, is == Less ? -1 : 0));
        if (is == Greater || is == GreaterEqual || is == Equal)
            out.low.push_back(moved(low, is == Greater ? 1 : 0));
        if (is == Differs) {
            const auto trim = [&](std::vector<Sum>& ends, int by) {
                for (size_t i = 0, count = ends.size(); i < count; ++i)
                    for (const auto* value : {&low, &high})
                        if (const auto gap = ends[i].minus(*value);
                            is_number(gap) && gap.number == 0) {
                            ends.push_back(moved(ends[i], by));
                            break;
                        }
            };
            if (const auto gap = low.minus(high); is_number(gap) && gap.number == 0) {
                trim(out.low, 1);
                trim(out.high, -1);
            }
        }
    }

    /// The limits of the loop @p key for code in @p at.
    Limits limits_of(const std::string& key, const Scope& at) {
        Limits out;
        const auto& scope = *loops_.at(key);
        const auto [first, by] = start_of(scope);
        if (first.known && by != 0)
            (by > 0 ? out.low : out.high).push_back(first.low);
        if (scope.loop->stopExpr->kind == SyntaxKind::InequalityExpression) {
            // `i != N` ends a loop that goes by one just before.
            const auto& stop = scope.loop->stopExpr->as<BinaryExpressionSyntax>();
            const auto end = read(*stop.right, scope);
            if (end.known && !end.loops && (by == 1 || by == -1)) {
                auto last = by > 0 ? end.high : end.low;
                last.number -= by;
                (by > 0 ? out.high : out.low).push_back(last);
            }
        } else {
            limit(*scope.loop->stopExpr, true, scope, key, out);
        }
        // From the outside in: `i != 0` tells something once 0 is the lowest.
        std::vector<const Scope*> branches;
        for (const auto* branch = &at; branch && branch != &scope; branch = branch->parent)
            if (branch->condition)
                branches.push_back(branch);
        for (auto it = branches.rbegin(); it != branches.rend(); ++it)
            limit(*(*it)->condition, (*it)->holds, *(*it)->parent, key, out);
        return out;
    }

    using Places = std::optional<std::set<std::pair<int64_t, int64_t>>>;

    /// Every place @p selector gets to in code in @p at, as first and last; none
    /// where a number is not known or the loops are long.
    Places all_of(const SelectorSyntax& selector, const Scope& at) {
        const auto [it, added] = places_.try_emplace({&selector, &at});
        if (added) { // without facts, it is the same for whatever it is compared with
            const auto facts = std::exchange(facts_, {});
            const auto open = std::exchange(open_, std::nullopt);
            it->second = walk_all(selector, at);
            if (open_)
                it->second.reset();
            facts_ = facts;
            open_ = open;
        }
        return it->second ? it->second : walk_all(selector, at);
    }

    Places walk_all(const SelectorSyntax& selector, const Scope& at) {
        std::vector<const Scope*> around; // from the outside in
        for (const auto* scope = &at; scope; scope = scope->parent)
            around.insert(around.begin(), scope);
        std::map<std::string, int64_t> round;
        std::set<std::pair<int64_t, int64_t>> found;
        int left = 64;
        const std::function<bool(size_t)> walk = [&](size_t next) {
            if (next == around.size()) {
                const auto place = read(selector, at);
                const auto low = number_in(place.low, round), high = number_in(place.high, round);
                // `Z ? 1 : 0` is one of two places, and not both.
                const bool range = selector.kind != SyntaxKind::BitSelect;
                if (!place.known || !low || !high || (!range && low != high))
                    return false;
                found.emplace(*low, *high);
                return true;
            }
            const auto& scope = *around[next];
            if (scope.condition && is_so(*scope.condition, *scope.parent, round) == !scope.holds)
                return true;
            if (!scope.loop || is_fixed(scope))
                return walk(next + 1);
            const auto [first, by] = start_of(scope);
            const auto start = number_in(first.low, round);
            if (!first.known || !start || by == 0)
                return false;
            const auto key = key_of(scope);
            loops_[key] = &scope;
            for (round[key] = *start;; round[key] += by) {
                const auto goes_on = is_so(*scope.loop->stopExpr, scope, round);
                if (!goes_on || (*goes_on && --left < 0))
                    return false;
                if (!*goes_on)
                    break;
                if (!walk(next + 1))
                    return false;
            }
            round.erase(key);
            return true;
        };
        return walk(0) ? Places(std::move(found)) : std::nullopt;
    }

    static std::optional<int64_t> number_in(Sum sum, const std::map<std::string, int64_t>& round) {
        for (const auto& [name, value] : round)
            if (const auto it = sum.names.find(name); it != sum.names.end()) {
                sum.number += it->second * value;
                sum.names.erase(it);
            }
        return is_number(sum) ? std::optional(sum.number) : std::nullopt;
    }

    /// Whether @p written holds in this round of the loops.
    std::optional<bool> is_so(const ExpressionSyntax& written, const Scope& scope,
                              const std::map<std::string, int64_t>& round, int depth = 0) {
        const auto* expr = strip_parens(&written);
        if (depth > 12)
            return std::nullopt;
        if (const auto so = computed(*expr, scope, round, depth))
            return so;
        const auto key = constant_key(*expr, scope, 0);
        if (!key)
            return std::nullopt;
        if (const auto fact = facts_.find(*key); fact != facts_.end())
            return fact->second;
        open_ = key;
        return std::nullopt;
    }

    std::optional<bool> computed(const ExpressionSyntax& written, const Scope& scope,
                                 const std::map<std::string, int64_t>& round, int depth) {
        const auto* expr = &written;
        if (expr->kind == SyntaxKind::UnaryLogicalNotExpression) {
            const auto inner = is_so(*expr->as<PrefixUnaryExpressionSyntax>().operand, scope, round,
                                     depth + 1);
            return inner ? std::optional(!*inner) : std::nullopt;
        }
        const auto* binary = expr->as_if<BinaryExpressionSyntax>();
        const bool all = expr->kind == SyntaxKind::LogicalAndExpression;
        if (all || expr->kind == SyntaxKind::LogicalOrExpression) {
            const auto a = is_so(*binary->left, scope, round, depth + 1);
            const auto b = is_so(*binary->right, scope, round, depth + 1);
            if (a == !all || b == !all)
                return !all;
            return a && b ? std::optional(all) : std::nullopt;
        }
        const auto value = [&](const ExpressionSyntax& side) -> std::optional<int64_t> {
            const auto read_side = read(side, scope);
            const auto low = number_in(read_side.low, round), high = number_in(read_side.high, round);
            return read_side.known && low == high ? low : std::nullopt;
        };
        if (!binary) {
            const auto number = value(*expr);
            return number ? std::optional(*number != 0) : std::nullopt;
        }
        const auto a = value(*binary->left), b = value(*binary->right);
        if (!a || !b)
            return std::nullopt;
        switch (expr->kind) {
            case SyntaxKind::LessThanExpression: return *a < *b;
            case SyntaxKind::LessThanEqualExpression: return *a <= *b;
            case SyntaxKind::GreaterThanExpression: return *a > *b;
            case SyntaxKind::GreaterThanEqualExpression: return *a >= *b;
            case SyntaxKind::EqualityExpression: return *a == *b;
            case SyntaxKind::InequalityExpression: return *a != *b;
            default: return std::nullopt;
        }
    }

    /// The highest or lowest @p sum gets in code in @p at, without loops.
    std::vector<Sum> ends(const Sum& sum, const Scope& at, bool highest, int depth = 0) {
        for (const auto& [name, count] : sum.names) {
            if (!loops_.contains(name))
                continue;
            std::vector<Sum> out;
            if (depth > 4 || --budget_ < 0)
                return out;
            const auto limits = limits_of(name, at);
            for (const auto& end : (count > 0) == highest ? limits.high : limits.low) {
                Sum next = sum;
                next.names.erase(name);
                next.add(end, count);
                if (next.sane() && out.size() < 16)
                    for (auto& found : ends(next, at, highest, depth + 1))
                        out.push_back(std::move(found));
            }
            return out;
        }
        return {sum};
    }

    /// Whether @p a and @p b are in two branches of one `case` that goes the
    /// same way in every round.
    bool cases_differ(const Scope& a, const Scope& b) {
        for (const auto* x = &a; x; x = x->parent)
            for (const auto* y = &b; x->choice && y; y = y->parent)
                if (x != y && x->choice == y->choice)
                    return constant_key(*x->choice->condition, *x->parent, 0).has_value();
        return false;
    }

    const Scope* own_;
    std::map<std::string, const Scope*> loops_; ///< by the name they have in a Sum
    std::map<std::string, bool> facts_; ///< conditions, by constant_key()
    std::map<std::pair<const SelectorSyntax*, const Scope*>, Places> places_;
    std::optional<std::string> open_; ///< a condition in what was read that has no value
    int products_{0};
    int& budget_;
};

/// The nets a piece of code reads and writes.
struct Access {
    std::set<int> reads;
    std::set<int> writes;
    std::set<int> unknown; ///< used, but whether read or written is not known

    void add(const Access& other) {
        unknown.insert(other.unknown.begin(), other.unknown.end());
        reads.insert(other.reads.begin(), other.reads.end());
        writes.insert(other.writes.begin(), other.writes.end());
    }
};

/// One name of `a[i].b.c`, with its selects.
struct NamePart {
    std::string_view name;
    const IdentifierSelectNameSyntax* selects{nullptr};
};

/// Reads one module.
class ModuleReader {
public:
    ModuleReader(Design& design, const ModuleDeclarationSyntax& node, const Scope& unit,
                 const std::vector<SourceLocation>& errors, const SourceManager& sm,
                 BufferID buffer)
        : design_(design), node_(node), sm_(sm), errors_(errors), buffer_(buffer) {
        top_.parent = &unit;
    }

    void import_from_unit(const PackageImportDeclarationSyntax& import) { add_import(import); }

    Module read() {
        out_.name = text_of(node_.header->name);
        out_.keyword = node_.kind == SyntaxKind::InterfaceDeclaration ? "interface"
                       : node_.kind == SyntaxKind::ProgramDeclaration ? "program"
                                                                      : "module";
        out_.line = design_.line_of(node_.header->name);
        out_.end_line = node_.endmodule.isMissing() ? last_line() : design_.line_of(node_.endmodule);

        declare_header();
        declare(node_.members, top_);
        for (const auto& [port, inner] : inner_ports_)
            connect_inner_port(port, *inner);
        read(node_.members, top_);
        link_aliases();
        settle_undeclared();
        merge_pins();
        index_pins();
        mark_shapes();
        add_notes();
        return std::move(out_);
    }

private:
    // ── Declarations ─────────────────────────────────────────────────────────

    int last_line() const {
        const auto last = node_.getLastToken();
        return std::max(design_.line_of(last), out_.line);
    }

    int add_net(Net net) {
        out_.nets.push_back(std::move(net));
        return int(out_.nets.size()) - 1;
    }

    void declare_net(Scope& scope, const Token& name, const TypeText& type, bool constant) {
        if (!name || name.valueText().empty())
            return;
        const auto [it, added] = scope.names.try_emplace(name.valueText());
        if (!added) {
            // `output q; reg [7:0] q;` declares one signal in two parts.
            if (it->second.kind == Symbol::Kind::Net) {
                auto& net = out_.nets[size_t(it->second.index)];
                if (net.range.empty() && !type.range.empty()) {
                    net.range = type.range;
                    net.bus = type.bus;
                }
                net.constant = net.constant || constant;
            }
            return;
        }
        Net net;
        net.name = scope.prefix + text_of(name);
        net.range = type.range;
        net.bus = type.bus;
        net.constant = constant;
        net.line = design_.line_of(name);
        it->second = {.kind = Symbol::Kind::Net, .index = add_net(std::move(net))};
    }

    static void declare_other(Scope& scope, const Token& name) {
        if (name && !name.valueText().empty())
            scope.names.try_emplace(name.valueText());
    }

    void declare_enum(Scope& scope, const DataTypeSyntax& type) {
        if (const auto* list = type.as_if<EnumTypeSyntax>())
            for (const auto* member : list->members)
                declare_other(scope, member->name);
    }

    void declare_parameters(Scope& scope, const ParameterDeclarationBaseSyntax& base) {
        if (const auto* values = base.as_if<ParameterDeclarationSyntax>()) {
            for (const auto* declarator : values->declarators) {
                declare_other(scope, declarator->name);
                if (values->keyword.kind == TokenKind::LocalParamKeyword && declarator->initializer)
                    if (const auto it = scope.names.find(declarator->name.valueText());
                        it != scope.names.end())
                        it->second.value = declarator->initializer->expr;
            }
        } else if (const auto* types = base.as_if<TypeParameterDeclarationSyntax>()) {
            for (const auto* declarator : types->declarators)
                declare_other(scope, declarator->name);
        }
    }

    void declare_header() {
        for (const auto* import : node_.header->imports)
            add_import(*import);
        if (node_.header->parameters)
            for (const auto* declaration : node_.header->parameters->declarations)
                declare_parameters(top_, *declaration);
        for (auto& port : design_.read_ports(node_)) {
            Net net;
            net.name = port.name;
            net.range = port.type.range;
            net.bus = port.type.bus;
            net.port = port.dir;
            net.line = port.line;
            const int index = add_net(std::move(net));
            out_.ports.push_back(index);
            if (port.is_interface)
                interfaces_.insert(index);
            // Views into a string that outlives them: Net::name moves with nets.
            const auto& name = names_.emplace_back(port.name);
            top_.names.try_emplace(name, Symbol{.kind = Symbol::Kind::Net, .index = index});
            if (port.inner)
                inner_ports_.emplace_back(index, port.inner);
        }
        // module m (.p(a)); input a;
        Design::for_each_renamed_port(node_, [&](const Token& outer, const Token& inner) {
            const auto it = top_.names.find(inner.valueText());
            if (it != top_.names.end() && it->second.kind == Symbol::Kind::Net)
                out_.nets[size_t(it->second.index)].port_name = text_of(outer);
        });
    }

    void add_import(const PackageImportDeclarationSyntax& import) {
        for (const auto* item : import.items) {
            if (item->item.kind == TokenKind::Star)
                packages_.push_back(text_of(item->package));
            else if (item->item && !item->item.valueText().empty() &&
                     top_.names.try_emplace(item->item.valueText()).second)
                imported_from_[item->item.valueText()] = text_of(item->package);
        }
    }

    Scope& child_scope(Scope& parent, const SyntaxNode& node, std::string_view label,
                       const std::string& context) {
        auto& scope = *scopes_.emplace_back(std::make_unique<Scope>());
        scope.parent = &parent;
        scope.prefix = parent.prefix + (label.empty() ? "" : std::string(label) + ".");
        scope.context = parent.context + (parent.context.empty() || context.empty() ? "" : ", ") +
                        context;
        scope_of_[&node] = &scope;
        if (!label.empty()) {
            // `if (A) begin : g .. end else begin : g .. end` is one name.
            auto& symbol = parent.names
                               .try_emplace(label, Symbol{.kind = Symbol::Kind::Generate})
                               .first->second;
            if (symbol.kind == Symbol::Kind::Generate)
                symbol.branches.push_back(&scope);
        }
        return scope;
    }

    /// Declares what a generate branch holds in a scope of its own.
    Scope& declare_branch(const SyntaxNode& body, Scope& parent, const std::string& context) {
        std::string_view label;
        const auto* block = body.as_if<GenerateBlockSyntax>();
        if (block && block->beginName)
            label = block->beginName->name.valueText();
        else if (block && block->label)
            label = block->label->name.valueText();
        auto& scope = child_scope(parent, body, label, context);
        if (block)
            declare(block->members, scope);
        else if (const auto* member = body.as_if<MemberSyntax>())
            declare(*member, scope);
        return scope;
    }

    void declare(const SyntaxList<MemberSyntax>& members, Scope& scope) {
        for (const auto* member : members)
            declare(*member, scope);
    }

    void declare(const MemberSyntax& member, Scope& scope) {
        switch (member.kind) {
            case SyntaxKind::DataDeclaration: {
                const auto& declaration = member.as<DataDeclarationSyntax>();
                declare_enum(scope, *declaration.type);
                const bool is_const = std::any_of(
                    declaration.modifiers.begin(), declaration.modifiers.end(),
                    [](const Token& token) { return token.kind == TokenKind::ConstKeyword; });
                const auto type = type_text(*declaration.type);
                for (const auto* declarator : declaration.declarators) {
                    if (is_const)
                        declare_other(scope, declarator->name);
                    else
                        declare_net(scope, declarator->name, with_dims(type, *declarator),
                                    declarator->initializer != nullptr);
                }
                return;
            }
            case SyntaxKind::NetDeclaration: {
                const auto& declaration = member.as<NetDeclarationSyntax>();
                declare_enum(scope, *declaration.type);
                const auto type = type_text(*declaration.type);
                const auto kind = declaration.netType.kind;
                const bool supply =
                    kind == TokenKind::Supply0Keyword || kind == TokenKind::Supply1Keyword;
                for (const auto* declarator : declaration.declarators)
                    declare_net(scope, declarator->name, with_dims(type, *declarator), supply);
                return;
            }
            case SyntaxKind::UserDefinedNetDeclaration: {
                const auto& declaration = member.as<UserDefinedNetDeclarationSyntax>();
                const TypeText type{":" + text_of(declaration.netType), true, false};
                for (const auto* declarator : declaration.declarators)
                    declare_net(scope, declarator->name, with_dims(type, *declarator), false);
                return;
            }
            case SyntaxKind::ParameterDeclarationStatement:
                declare_parameters(scope,
                                   *member.as<ParameterDeclarationStatementSyntax>().parameter);
                return;
            case SyntaxKind::TypedefDeclaration:
                declare_enum(scope, *member.as<TypedefDeclarationSyntax>().type);
                declare_other(scope, member.as<TypedefDeclarationSyntax>().name);
                return;
            case SyntaxKind::GenvarDeclaration:
                for (const auto* name : member.as<GenvarDeclarationSyntax>().identifiers)
                    declare_other(scope, name->identifier);
                return;
            case SyntaxKind::PackageImportDeclaration:
                add_import(member.as<PackageImportDeclarationSyntax>());
                return;
            case SyntaxKind::FunctionDeclaration:
            case SyntaxKind::TaskDeclaration: {
                const auto& subroutine = member.as<FunctionDeclarationSyntax>();
                if (const auto name = plain_identifier(subroutine.prototype->name); !name.empty())
                    scope.names.try_emplace(name, Symbol{.kind = Symbol::Kind::Subroutine,
                                                         .scope = &scope,
                                                         .subroutine = &subroutine});
                return;
            }
            case SyntaxKind::DPIImport:
                if (const auto& method = *member.as<DPIImportSyntax>().method;
                    !plain_identifier(method.name).empty())
                    scope.names.try_emplace(
                        plain_identifier(method.name),
                        Symbol{.kind = Symbol::Kind::Foreign, .prototype = &method});
                return;
            case SyntaxKind::LetDeclaration:
                if (const auto& let = member.as<LetDeclarationSyntax>(); let.identifier)
                    scope.names.try_emplace(
                        let.identifier.valueText(),
                        Symbol{.kind = Symbol::Kind::Let, .scope = &scope, .let = &let});
                return;
            case SyntaxKind::ClockingDeclaration:
                declare_other(scope, member.as<ClockingDeclarationSyntax>().blockName);
                return;
            case SyntaxKind::ClassDeclaration:
                declare_other(scope, member.as<ClassDeclarationSyntax>().name);
                return;
            case SyntaxKind::NetTypeDeclaration:
                nettypes_.insert(member.as<NetTypeDeclarationSyntax>().name.valueText());
                return;
            case SyntaxKind::HierarchyInstantiation:
                declare_instances(member.as<HierarchyInstantiationSyntax>(), scope);
                return;
            case SyntaxKind::GenerateRegion:
                declare(member.as<GenerateRegionSyntax>().members, scope);
                return;
            case SyntaxKind::GenerateBlock:
                declare_branch(member, scope, {});
                return;
            case SyntaxKind::LoopGenerate: {
                const auto& loop = member.as<LoopGenerateSyntax>();
                auto& branch = declare_branch(
                    *loop.block, scope,
                    "for " + text_of(loop.identifier) + "=" + compact_text(*loop.initialExpr) +
                        "; " + compact_text(*loop.stopExpr) + "; " +
                        compact_text(*loop.iterationExpr));
                declare_other(branch, loop.identifier);
                branch.loop = &loop;
                return;
            }
            case SyntaxKind::IfGenerate: {
                const auto& conditional = member.as<IfGenerateSyntax>();
                const auto condition = "if (" + compact_text(*conditional.condition) + ")";
                const auto branch = [&](const SyntaxNode& body, const std::string& context, bool holds) {
                    auto& inner = declare_branch(body, scope, context);
                    inner.condition = conditional.condition;
                    inner.holds = holds;
                };
                branch(*conditional.block, condition, true);
                if (conditional.elseClause)
                    branch(*conditional.elseClause->clause, "else of " + condition, false);
                return;
            }
            case SyntaxKind::CaseGenerate: {
                const auto& choice = member.as<CaseGenerateSyntax>();
                const auto head = "case (" + compact_text(*choice.condition) + ") ";
                for (const auto* item : choice.items) {
                    if (const auto* standard = item->as_if<StandardCaseItemSyntax>())
                        declare_branch(*standard->clause, scope,
                                       head + compact_text(*standard->expressions[0]) +
                                           (standard->expressions.size() > 1 ? ".." : ""))
                            .choice = &choice;
                    else if (const auto* fallback = item->as_if<DefaultCaseItemSyntax>())
                        declare_branch(*fallback->clause, scope, head + "default").choice = &choice;
                }
                return;
            }
            default:
                return;
        }
    }

    void declare_instances(const HierarchyInstantiationSyntax& statement, Scope& scope) {
        const auto type = text_of(statement.type);
        const auto* child = design_.find(type);
        for (const auto* instance : statement.instances) {
            Block block;
            block.type = type;
            block.context = scope.context;
            block.resolved = child != nullptr;
            block.kind = child && child->is_interface ? BlockKind::Interface : BlockKind::Instance;
            if (child) {
                block.def_uri = child->uri;
                block.def_line = child->line;
                block.def_col = child->col;
            }
            Token name;
            if (instance->decl) {
                name = instance->decl->name;
                block.name = scope.prefix + text_of(name);
                if (!instance->decl->dimensions.empty()) {
                    array_names_[int(out_.blocks.size())] = block.name;
                    block.name += dims_text(instance->decl->dimensions);
                }
            }
            block.line = design_.line_of(name ? name : statement.type);
            if (block.name.empty())
                block.name = "(no name)";
            const int index = int(out_.blocks.size());
            block_scopes_.resize(size_t(index) + 1);
            block_scopes_.back() = &scope;
            out_.blocks.push_back(std::move(block));
            block_of_[instance] = index;
            if (name && !name.valueText().empty())
                scope.names.try_emplace(name.valueText(),
                                        Symbol{.kind = Symbol::Kind::Instance, .index = index});
        }
    }

    // ── Names ────────────────────────────────────────────────────────────────

    const Symbol* lookup(std::string_view name, const Scope* scope) const {
        for (; scope; scope = scope->parent)
            if (const auto it = scope->names.find(name); it != scope->names.end())
                return &it->second;
        return nullptr;
    }

    /// The net that stands for an instance read or written by name.  An
    /// interface is one net with all it holds; `u_a.x` of a module is `x`.
    /// `bus[0]` and `bus[1]` are two things, and so are `g[0].bus` and
    /// `g[1].bus`: each is a net of its own, named as @p path writes it.
    int instance_net(int block, std::span<const NamePart> path, const std::string& member,
                     bool written) {
        const auto& target = out_.blocks[size_t(block)];
        const bool whole = target.kind == BlockKind::Interface || !target.resolved || member.empty();
        const auto array = array_names_.find(block);
        auto name = array == array_names_.end() ? target.name : array->second;
        std::string pin, key;
        if (std::any_of(path.begin(), path.end(), [](const auto& part) { return part.selects; })) {
            const auto plain = text_of_parts(path);
            std::string as_written;
            for (const auto& part : path) {
                as_written += (as_written.empty() ? "" : ".") + std::string(part.name);
                if (part.selects)
                    for (const auto* select : part.selects->selectors)
                        as_written += compact_text(*select);
            }
            // Under the scope it is declared in, which the source may leave out.
            const auto scope = name.ends_with(plain) ? name.substr(0, name.size() - plain.size())
                                                     : std::string{};
            pin = path.size() == 1 ? as_written.substr(plain.size()) : as_written;
            name = scope + as_written;
            key = "#" + index_scopes(path);
        }
        if (!whole)
            name += "." + member;
        const auto [it, added] = instance_nets_.try_emplace(name + key, -1);
        if (added) {
            Net net;
            net.name = name;
            net.bus = whole;
            net.line = target.line;
            it->second = add_net(std::move(net));
            if (whole)
                interfaces_.insert(it->second);
        }
        if (!key.empty())
            note_element(block, it->second, name, whole ? "" : member, path);
        const auto dir = target.kind == BlockKind::Interface ? PinDir::InOut
                         : !target.resolved || member.empty() ? PinDir::Unknown
                         : written                            ? PinDir::In
                                                              : PinDir::Out;
        const auto shown = !whole ? pin + "." + member : pin.empty() ? std::string("(all)") : pin;
        add_pin({.block = block, .net = it->second, .dir = dir, .name = shown});
        return it->second;
    }

    /// An element of an array that the module names.
    struct Element {
        std::string name;
        std::string member; ///< of the instance; empty: all of it
        std::vector<const SelectorSyntax*> subscripts{};
        std::vector<const Scope*> scopes{}; ///< where it is used
    };

    /// `arr[i] in 2 loops, arr[j] and arr[0]`.
    static std::string group_text(const std::vector<Element>& elements,
                                  const std::vector<size_t>& group) {
        std::vector<std::pair<std::string, int>> names;
        for (const auto one : group) {
            const auto& name = elements[one].name;
            const auto it = std::find_if(names.begin(), names.end(),
                                         [&](const auto& seen) { return seen.first == name; });
            if (it == names.end())
                names.emplace_back(name, 1);
            else
                ++it->second;
        }
        std::string out;
        for (size_t i = 0; i < names.size(); ++i) {
            out += i == 0 ? "" : i + 1 == names.size() ? " and " : ", ";
            out += names[i].first;
            if (names[i].second > 1)
                out += " in " + std::to_string(names[i].second) + " loops";
        }
        return out;
    }

    /// Keeps where the element @p net is used, for note_shared_elements().
    void note_element(int block, int net, const std::string& name, const std::string& member,
                      std::span<const NamePart> path) {
        auto& elements = elements_[block];
        const auto [at, added] = element_of_.try_emplace(net, elements.size());
        if (added) {
            Element element{.name = name, .member = member};
            for (const auto& part : path)
                if (part.selects)
                    for (const auto* select : part.selects->selectors)
                        if (select->selector)
                            element.subscripts.push_back(select->selector);
            elements.push_back(std::move(element));
        }
        const auto* scope = path_scope_;
        while (scope->passing)
            scope = scope->parent;
        auto& scopes = elements[at->second].scopes;
        if (scopes.size() < 4 && std::find(scopes.begin(), scopes.end(), scope) == scopes.end())
            scopes.push_back(scope);
    }

    /// Lines that may stand for one thing: `arr[i]` of one loop and `arr[j]` of
    /// the next.  Each group has only what may be the same as all others in it.
    void note_shared_elements() {
        constexpr size_t kMost = 32;     // each is compared with each
        constexpr size_t kLongest = 120; // a longer line helps nobody
        int budget = 200'000;
        for (const auto& [block, elements] : elements_) {
            const size_t count = elements.size();
            if (count < 2 || count > kMost)
                continue;
            SubscriptReader reader(block_scopes_[size_t(block)], budget);
            const auto meet = [&](const Element& a, const Element& b) {
                if (a.member != b.member || a.subscripts.size() != b.subscripts.size())
                    return false;
                for (const auto* at : a.scopes)
                    for (const auto* bt : b.scopes) {
                        bool all = true;
                        for (size_t i = 0; all && i < a.subscripts.size(); ++i)
                            all = reader.may_meet(*a.subscripts[i], *at, *b.subscripts[i], *bt);
                        if (all)
                            return true;
                    }
                return false;
            };
            std::vector<std::vector<bool>> edge(count, std::vector<bool>(count)), said = edge;
            for (size_t i = 0; i < count; ++i)
                for (size_t k = i + 1; k < count; ++k)
                    edge[i][k] = edge[k][i] = meet(elements[i], elements[k]);
            std::vector<std::string> groups;
            for (size_t i = 0; i < count; ++i)
                for (size_t k = i + 1; k < count; ++k) {
                    if (!edge[i][k] || said[i][k])
                        continue;
                    std::vector<size_t> group{i, k};
                    for (size_t next = 0; next < count; ++next)
                        if (std::all_of(group.begin(), group.end(),
                                        [&](size_t one) { return edge[one][next]; }))
                            group.push_back(next);
                    for (const auto a : group)
                        for (const auto b : group)
                            said[a][b] = true;
                    const auto words = group_text(elements, group);
                    if (std::find(groups.begin(), groups.end(), words) == groups.end())
                        groups.push_back(words);
                }
            auto text = std::string("these lines may be one ") +
                        (elements[0].member.empty() ? "element: " : "signal: ");
            for (size_t i = 0; i < groups.size(); ++i)
                text += (i ? "; " : "") + groups[i];
            if (!groups.empty() && text.size() <= kLongest)
                out_.notes.push_back(std::move(text));
        }
    }

    /// Where the names in the selects of @p path are declared: the `i` of one
    /// generate loop is not that of the next.
    std::string index_scopes(std::span<const NamePart> path) const {
        struct Reader : SyntaxVisitor<Reader> {
            std::vector<std::string_view> names;
            void handle(const BinaryExpressionSyntax& node) { visit_operands(node, *this); }
            void handle(const IdentifierNameSyntax& node) {
                names.push_back(node.identifier.valueText());
            }
        } reader;
        for (const auto& part : path)
            if (part.selects)
                for (const auto* select : part.selects->selectors)
                    select->visit(reader);
        std::string out;
        for (const auto name : reader.names)
            for (const auto* scope = path_scope_; scope; scope = scope->parent)
                if (scope->names.contains(name)) {
                    out += std::to_string(reinterpret_cast<uintptr_t>(scope)) + ",";
                    break;
                }
        return out;
    }

    /// A name nothing here declares: an implicit net, or something of a file
    /// that is not indexed.  settle_undeclared() tells which.
    int undeclared_net(std::string_view name) {
        const auto [it, added] = undeclared_.try_emplace(std::string(name), -1);
        if (added) {
            Net net;
            net.name = std::string(name);
            net.declared = false;
            it->second = add_net(std::move(net));
        }
        return it->second;
    }

    /// The package a name comes from, or empty.
    std::string imported_from(std::string_view name) const {
        if (const auto it = imported_from_.find(name); it != imported_from_.end())
            return it->second;
        for (const auto& package : packages_)
            if (design_.package_has(package, std::string(name)).value_or(false))
                return package;
        return {};
    }
    bool imported(std::string_view name) const { return !imported_from(name).empty(); }

    static std::string text_of_parts(std::span<const NamePart> parts) {
        std::string out;
        for (const auto& part : parts)
            out += (out.empty() ? "" : ".") + std::string(part.name);
        return out;
    }

    /// The nets `parts` names seen from @p scope: none for what is no net,
    /// several where branches of a generate have a block of the same name.
    std::vector<int> nets_of(std::span<const NamePart> parts, const Scope& scope, bool written) {
        std::vector<int> out;
        if (parts.empty() || parts[0].name.empty())
            return out;
        const auto* symbol = lookup(parts[0].name, &scope);
        if (!symbol) {
            const auto package = parts.size() == 1 ? imported_from(parts[0].name) : std::string{};
            if (package.empty())
                out.push_back(undeclared_net(text_of_parts(parts)));
            else
                note_package_value(package, std::string(parts[0].name));
            return out;
        }
        path_ = parts;
        path_scope_ = &scope;
        if (!add_nets(*symbol, parts, written, out))
            out.push_back(undeclared_net(text_of_parts(parts)));
        return out;
    }

    /// False when a generate block has nothing of that name.
    bool add_nets(const Symbol& symbol, std::span<const NamePart> parts, bool written,
                  std::vector<int>& out) {
        switch (symbol.kind) {
            case Symbol::Kind::Net:
                out.push_back(symbol.index);
                return true;
            case Symbol::Kind::Instance:
                out.push_back(instance_net(symbol.index, path_.first(path_.size() - parts.size() + 1),
                                           text_of_parts(parts.subspan(1)), written));
                return true;
            case Symbol::Kind::Outside:
                outside_.insert(text_of_parts(parts));
                return true;
            case Symbol::Kind::Generate: {
                bool any = parts.size() == 1;
                for (const auto* branch : symbol.branches)
                    if (parts.size() > 1)
                        if (const auto it = branch->names.find(parts[1].name);
                            it != branch->names.end())
                            any = add_nets(it->second, parts.subspan(1), written, out) || any;
                return any;
            }
            default:
                if (const auto it = imported_from_.find(parts[0].name);
                    it != imported_from_.end() && lookup(parts[0].name, &top_) == &symbol)
                    note_package_value(it->second, std::string(parts[0].name));
                return true;
        }
    }

    /// A variable of a package is a signal, though none of this module.
    void note_package_value(const std::string& package, const std::string& name) {
        const auto value = design_.package_value(package, name);
        if (value && value->kind == "variable")
            outside_.insert(package + "::" + name);
        else if (!value && !design_.package_has(package, name))
            outside_.insert(package + "::" + name + " (package not found)");
    }

    /// A name with `::`, `$root` or `$unit` that is read or written.
    void note_scoped(const NameSyntax& name) {
        std::vector<const NameSyntax*> parts;
        bool first_is_scope = false;
        const std::function<void(const NameSyntax&)> flatten = [&](const NameSyntax& node) {
            if (const auto* scoped = node.as_if<ScopedNameSyntax>()) {
                flatten(*scoped->left);
                if (parts.size() == 1)
                    first_is_scope = scoped->separator.kind == TokenKind::DoubleColon;
                flatten(*scoped->right);
            } else {
                parts.push_back(&node);
            }
        };
        flatten(name);
        if (parts.size() < 2)
            return;
        if (parts[0]->kind == SyntaxKind::RootScope || parts[0]->kind == SyntaxKind::UnitScope) {
            outside_.insert(compact_text(name));
            return;
        }
        const auto word = [](const NameSyntax& part) -> std::string {
            if (const auto* plain = part.as_if<IdentifierNameSyntax>())
                return text_of(plain->identifier);
            if (const auto* select = part.as_if<IdentifierSelectNameSyntax>())
                return text_of(select->identifier);
            return {};
        };
        const auto package = word(*parts[0]);
        const auto member = word(*parts[1]);
        // `type_t::X` is of a class, which holds no wires.
        if (first_is_scope && !package.empty() && !member.empty() && !lookup(package, &top_))
            note_package_value(package, member);
    }

    // ── Expressions and statements ───────────────────────────────────────────

    /// Collects what code reads and writes.  Local variables live in scopes of
    /// their own and never become nets.
    struct CodeReader : SyntaxVisitor<CodeReader> {
        ModuleReader& owner;
        const Scope* scope;
        Access& access;
        const Clocking* clocking{nullptr};
        std::set<std::string> resets;  ///< as written
        bool in_reset_test{false};     ///< reading a reset there is no use of it
        /// Set while a subroutine is read: what it calls, instead of the effects.
        std::vector<const Symbol*>* calls{nullptr};

        CodeReader(ModuleReader& owner, const Scope& scope, Access& access)
            : owner(owner), scope(&scope), access(access) {}

        /// Splits a name into its parts and reads the selects in it.  False
        /// for a name of a package or class.
        bool split(const NameSyntax& name, std::vector<NamePart>& parts) {
            if (const auto* scoped = name.as_if<ScopedNameSyntax>())
                return split(*scoped->left, parts) &&
                       scoped->separator.kind == TokenKind::Dot && split(*scoped->right, parts);
            if (const auto* plain = name.as_if<IdentifierNameSyntax>()) {
                parts.push_back({plain->identifier.valueText(), nullptr});
                return true;
            }
            if (const auto* select = name.as_if<IdentifierSelectNameSyntax>()) {
                parts.push_back({select->identifier.valueText(), select});
                return true;
            }
            return false;
        }

        void use(const NameSyntax& name, bool written) {
            std::vector<NamePart> parts;
            const bool local = split(name, parts);
            for (const auto& part : parts)
                if (part.selects)
                    for (const auto* select : part.selects->selectors)
                        select->visit(*this);
            if (in_reset_test && resets.contains(compact_text(name)))
                return;
            if (!local) {
                owner.note_scoped(name);
                return;
            }
            if (parts.size() == 1 && call(parts[0].name))
                return;
            for (const int net : owner.nets_of(parts, *scope, written))
                (written ? access.writes : access.reads).insert(net);
        }

        void enter(const Symbol& subroutine) {
            if (calls)
                calls->push_back(&subroutine);
            else
                access.add(owner.effects(subroutine));
        }

        void enter_let(const Symbol& symbol) {
            if (lets.size() > 16)
                return; // a let cannot be recursive; broken code can
            lets.push_back(&symbol);
            Scope local{.passing = true};
            local.parent = symbol.scope;
            if (symbol.let->portList)
                for (const auto* port : symbol.let->portList->ports)
                    local.names.try_emplace(port->name.valueText());
            const auto* outer = std::exchange(scope, &local);
            symbol.let->expr->visit(*this);
            scope = outer;
            lets.pop_back();
        }
        std::vector<const Symbol*> lets;

        /// Something is done with @p expr, but not known what.
        void use_unknown(const PropertyExprSyntax& expr) {
            const auto* value = connection_expression(&expr);
            if (!value || !can_be_driven(*value)) {
                expr.visit(*this);
                return;
            }
            Access found;
            CodeReader reader(owner, *scope, found);
            reader.calls = calls;
            reader.write(*value);
            access.reads.insert(found.reads.begin(), found.reads.end());
            access.unknown.insert(found.writes.begin(), found.writes.end());
            access.unknown.insert(found.unknown.begin(), found.unknown.end());
        }

        /// `f` without parentheses, or as the name in front of them.
        bool call(std::string_view name) {
            const auto* symbol = owner.lookup(name, scope);
            if (symbol && symbol->kind == Symbol::Kind::Let)
                enter_let(*symbol);
            else if (symbol && symbol->kind == Symbol::Kind::Subroutine)
                enter(*symbol);
            else
                return false;
            return true;
        }

        void write(const ExpressionSyntax& expr) {
            if (const auto* name = expr.as_if<NameSyntax>()) {
                use(*name, true);
            } else if (const auto* paren = expr.as_if<ParenthesizedExpressionSyntax>()) {
                write(*paren->expression);
            } else if (const auto* member = expr.as_if<MemberAccessExpressionSyntax>()) {
                write(*member->left);
            } else if (const auto* element = expr.as_if<ElementSelectExpressionSyntax>()) {
                write(*element->left);
                element->select->visit(*this);
            } else if (const auto* list = expr.as_if<ConcatenationExpressionSyntax>()) {
                for (const auto* part : list->expressions)
                    write(*part);
            } else if (const auto* stream = expr.as_if<StreamingConcatenationExpressionSyntax>()) {
                for (const auto* part : stream->expressions) {
                    write(*part->expression);
                    if (part->withRange)
                        part->withRange->visit(*this);
                }
            } else if (const auto* pattern = expr.as_if<AssignmentPatternExpressionSyntax>()) {
                if (const auto* items = pattern->pattern->as_if<SimpleAssignmentPatternSyntax>())
                    for (const auto* part : items->items)
                        write(*part);
                else if (const auto* keyed =
                             pattern->pattern->as_if<StructuredAssignmentPatternSyntax>())
                    for (const auto* item : keyed->items)
                        write(*item->expr);
            } else {
                expr.visit(*this);
            }
        }

        template <typename Fn> void in_scope(Fn&& fn) {
            Scope local{.passing = true};
            local.parent = scope;
            const auto* outer = std::exchange(scope, &local);
            fn(local);
            scope = outer;
        }

        void declare_locals(Scope& local, const DataDeclarationSyntax& declaration) {
            owner.declare_enum(local, *declaration.type);
            for (const auto* declarator : declaration.declarators) {
                if (declarator->initializer)
                    declarator->initializer->expr->visit(*this);
                declare_other(local, declarator->name);
            }
        }

        void handle(const NameSyntax& node) { use(node, false); }
        void handle(const IdentifierNameSyntax& node) { use(node, false); }
        void handle(const IdentifierSelectNameSyntax& node) { use(node, false); }
        void handle(const ScopedNameSyntax& node) { use(node, false); }
        void handle(const DataTypeSyntax&) {}
        void handle(const NamedTypeSyntax& node) {
            // `f(x)` may parse a plain name as a type.
            if (const auto name = plain_identifier(node.name); !name.empty()) {
                const auto* symbol = owner.lookup(name, scope);
                if (symbol && symbol->kind != Symbol::Kind::Other)
                    use(*node.name, false);
            }
        }
        void handle(const CastExpressionSyntax& node) { node.right->visit(*this); }
        void handle(const AssignmentPatternExpressionSyntax& node) { node.pattern->visit(*this); }
        void handle(const AssignmentPatternItemSyntax& node) { node.expr->visit(*this); }
        void handle(const TimingControlExpressionSyntax& node) { node.expr->visit(*this); }
        void handle(const NamedArgumentSyntax& node) {
            if (node.expr)
                node.expr->visit(*this);
        }
        // What only a simulator looks at is no wire.
        void handle(const ImmediateAssertionStatementSyntax&) {}
        void handle(const ConcurrentAssertionStatementSyntax&) {}
        void handle(const DisableStatementSyntax&) {}

        void handle(const BinaryExpressionSyntax& node) {
            if (!is_assignment(node.kind)) {
                visit_operands(node, *this);
                return;
            }
            write(*node.left);
            if (node.kind != SyntaxKind::AssignmentExpression &&
                node.kind != SyntaxKind::NonblockingAssignmentExpression)
                node.left->visit(*this);
            node.right->visit(*this);
        }
        void handle(const PrefixUnaryExpressionSyntax& node) {
            if (node.kind == SyntaxKind::UnaryPreincrementExpression ||
                node.kind == SyntaxKind::UnaryPredecrementExpression)
                write(*node.operand);
            node.operand->visit(*this);
        }
        void handle(const PostfixUnaryExpressionSyntax& node) {
            write(*node.operand);
            node.operand->visit(*this);
        }
        void handle(const EventTriggerStatementSyntax& node) { use(*node.name, true); }

        void handle(const BlockStatementSyntax& node) {
            in_scope([&](Scope& local) {
                for (const auto* item : node.items) {
                    if (const auto* declaration = item->as_if<DataDeclarationSyntax>())
                        declare_locals(local, *declaration);
                    else if (const auto* parameter =
                                 item->as_if<ParameterDeclarationStatementSyntax>())
                        owner.declare_parameters(local, *parameter->parameter);
                    else if (!item->as_if<MemberSyntax>())
                        item->visit(*this);
                }
            });
        }
        void handle(const ForLoopStatementSyntax& node) {
            in_scope([&](Scope& local) {
                for (const auto* item : node.initializers) {
                    if (const auto* variable = item->as_if<ForVariableDeclarationSyntax>()) {
                        if (variable->declarator->initializer)
                            variable->declarator->initializer->expr->visit(*this);
                        declare_other(local, variable->declarator->name);
                    } else {
                        item->visit(*this);
                    }
                }
                if (node.stopExpr)
                    node.stopExpr->visit(*this);
                for (const auto* step : node.steps)
                    step->visit(*this);
                node.statement->visit(*this);
            });
        }
        void handle(const ForeachLoopStatementSyntax& node) {
            in_scope([&](Scope& local) {
                node.loopList->arrayName->visit(*this);
                for (const auto* name : node.loopList->loopVariables)
                    if (const auto* variable = name->as_if<IdentifierNameSyntax>())
                        declare_other(local, variable->identifier);
                node.statement->visit(*this);
            });
        }
        void handle(const ArrayOrRandomizeMethodExpressionSyntax& node) {
            node.method->visit(*this);
            in_scope([&](Scope& local) {
                local.names.try_emplace("item");
                if (node.args)
                    node.args->visit(*this);
            });
        }
        void handle(const ConditionalPredicateSyntax& node) {
            const bool tests_reset =
                clocking && std::find(clocking->reset_tests.begin(), clocking->reset_tests.end(),
                                      &node) != clocking->reset_tests.end();
            if (!tests_reset) {
                visitDefault(node);
                return;
            }
            in_reset_test = true;
            visitDefault(node);
            in_reset_test = false;
        }

        void handle(const InvocationExpressionSyntax& node) {
            const auto arguments = [&](auto&& each) {
                if (!node.arguments)
                    return;
                size_t position = 0;
                for (const auto* argument : node.arguments->parameters) {
                    const PropertyExprSyntax* expr = nullptr;
                    std::string_view name;
                    if (const auto* ordered = argument->as_if<OrderedArgumentSyntax>())
                        expr = ordered->expr;
                    else if (const auto* named = argument->as_if<NamedArgumentSyntax>()) {
                        expr = named->expr;
                        name = named->name.valueText();
                    }
                    if (expr)
                        each(position, name, *expr);
                    ++position;
                }
            };
            if (const auto* system = node.left->as_if<SystemNameSyntax>()) {
                const auto name = system->systemIdentifier.valueText();
                static const std::set<std::string_view> constant{
                    "$bits", "$size",       "$left",     "$right",    "$low",         "$high",
                    "$typename", "$increment", "$dimensions", "$unpacked_dimensions", "$isunbounded"};
                if (constant.contains(name))
                    return;
                // The arguments a system task fills in: from .. to.
                static const std::map<std::string_view, std::pair<size_t, size_t>> outputs{
                    {"$readmemh", {1, 1}},  {"$readmemb", {1, 1}}, {"$value$plusargs", {1, 1}},
                    {"$sformat", {0, 0}},   {"$swrite", {0, 0}},   {"$fgets", {0, 0}},
                    {"$fread", {0, 0}},     {"$cast", {0, 0}},     {"$sscanf", {2, 99}},
                    {"$fscanf", {2, 99}}};
                const auto fills = outputs.find(name);
                arguments([&](size_t position, std::string_view, const PropertyExprSyntax& expr) {
                    const auto* value = connection_expression(&expr);
                    if (fills != outputs.end() && value && position >= fills->second.first &&
                        position <= fills->second.second)
                        write(*value);
                    else
                        expr.visit(*this);
                });
                return;
            }
            const auto name = plain_identifier(node.left);
            const auto* symbol = name.empty() ? nullptr : owner.lookup(name, scope);
            const auto pass = [&](const Formals& formals) {
                arguments([&](size_t position, std::string_view by_name,
                              const PropertyExprSyntax& expr) {
                    auto dir = PortDir::Unknown;
                    for (size_t i = 0; i < formals.size(); ++i)
                        if (by_name.empty() ? i == position : formals[i].first == by_name)
                            dir = formals[i].second;
                    const auto* value = connection_expression(&expr);
                    if (dir == PortDir::Unknown) {
                        use_unknown(expr);
                        return;
                    }
                    if (dir != PortDir::In && value)
                        write(*value);
                    if (dir != PortDir::Out || !value)
                        expr.visit(*this);
                });
            };
            const auto read_arguments = [&] {
                arguments([&](size_t, std::string_view, const PropertyExprSyntax& expr) {
                    expr.visit(*this);
                });
            };
            if (symbol && symbol->kind == Symbol::Kind::Subroutine) {
                enter(*symbol);
                pass(formals(*symbol->subroutine));
                return;
            }
            if (symbol && symbol->kind == Symbol::Kind::Foreign) {
                pass(formals(*symbol->prototype));
                return;
            }
            if (symbol && symbol->kind == Symbol::Kind::Let) {
                enter_let(*symbol);
                read_arguments();
                return;
            }
            const auto unresolved = [&](const std::string& what) {
                arguments([&](size_t, std::string_view, const PropertyExprSyntax& expr) {
                    const auto before = access.unknown.size();
                    use_unknown(expr);
                    if (access.unknown.size() != before)
                        owner.unknown_calls_.insert(what);
                });
            };
            if (!name.empty()) { // of an imported package
                const auto package = owner.imported_from(name);
                const auto value = package.empty()
                                       ? std::nullopt
                                       : owner.design_.package_value(package, std::string(name));
                if (value && !value->signature.empty())
                    pass(owner.keep(parse_formals(value->signature)));
                else
                    unresolved(std::string(name));
                return;
            }
            const auto* scoped = node.left->as_if<ScopedNameSyntax>();
            if (scoped && scoped->separator.kind == TokenKind::DoubleColon) {
                const auto package = plain_identifier(scoped->left);
                const auto member = plain_identifier(scoped->right);
                const auto value =
                    package.empty() || member.empty()
                        ? std::nullopt
                        : owner.design_.package_value(std::string(package), std::string(member));
                if (value && !value->signature.empty())
                    pass(owner.keep(parse_formals(value->signature)));
                else
                    unresolved(compact_text(*node.left));
                return;
            }
            if (!scoped) {
                node.left->visit(*this);
                read_arguments();
                return;
            }
            // `x.method(..)`: what it does with x depends on what x is.
            static const std::set<std::string_view> changes{
                "push_back", "push_front", "pop_back", "pop_front", "insert",
                "delete",    "sort",       "rsort",    "reverse",   "shuffle"};
            static const std::set<std::string_view> asks{
                "size",  "num",   "name",   "next",       "prev",       "first", "last",
                "len",   "exists", "sum",   "product",    "and",        "or",    "xor",
                "min",   "max",   "unique", "find",       "find_index", "find_first",
                "find_first_index", "find_last", "find_last_index", "getc", "substr",
                "toupper", "tolower", "compare", "icompare", "atoi", "atohex", "atobin"};
            std::vector<NamePart> parts;
            if (!split(*scoped->left, parts)) {
                owner.note_scoped(*scoped->left);
                read_arguments();
                return;
            }
            for (const auto& part : parts)
                if (part.selects)
                    for (const auto* select : part.selects->selectors)
                        select->visit(*this);
            const auto method = plain_identifier(scoped->right);
            const auto nets = owner.nets_of(parts, *scope, false);
            const bool plain = std::none_of(nets.begin(), nets.end(), [&](int net) {
                return owner.interfaces_.contains(net);
            });
            if (plain && (changes.contains(method) || asks.contains(method))) {
                access.reads.insert(nets.begin(), nets.end());
                if (changes.contains(method))
                    access.writes.insert(nets.begin(), nets.end());
                read_arguments();
            } else {
                access.unknown.insert(nets.begin(), nets.end());
                if (!nets.empty())
                    owner.unknown_calls_.insert(compact_text(*node.left));
                unresolved(compact_text(*node.left));
            }
        }
    };


    using Formals = std::vector<std::pair<std::string_view, PortDir>>;

    /// The arguments in the text of `task t(input a, output [3:0] b = 1)`.
    static std::vector<std::pair<std::string, PortDir>> parse_formals(std::string_view text) {
        std::vector<std::pair<std::string, PortDir>> out;
        const auto open = text.find('(');
        if (open == std::string_view::npos)
            return out;
        auto dir = PortDir::In;
        std::vector<std::string> words{{}}; // of one argument, up to its default
        int depth = 0;
        bool named = false;
        for (size_t i = open + 1; i < text.size(); ++i) {
            const char c = text[i];
            const bool ends = depth == 0 && (c == ',' || c == ')');
            if (ends) {
                std::erase(words, "");
                if (!words.empty()) {
                    if (const auto own = port_dir(words[0]); own != PortDir::Unknown)
                        dir = own;
                    else if (words.size() > 1 && words[0] == "const")
                        dir = PortDir::In; // const ref
                    out.emplace_back(words.back(), dir);
                }
                words = {{}};
                named = false;
                if (c == ')')
                    break;
                continue;
            }
            if (c == '(' || c == '[' || c == '{')
                ++depth;
            if (depth == 0 && c == '=')
                named = true;
            const bool word = c == '_' || c == '$' || c == ':' ||
                              std::isalnum(static_cast<unsigned char>(c));
            if (depth == 0 && !named) {
                if (word)
                    words.back() += c;
                else if (!words.back().empty())
                    words.emplace_back();
            }
            if (c == ')' || c == ']' || c == '}')
                --depth;
        }
        return out;
    }

    Formals keep(const std::vector<std::pair<std::string, PortDir>>& formals) {
        Formals out;
        for (const auto& [name, dir] : formals)
            out.emplace_back(names_.emplace_back(name), dir);
        return out;
    }

    static Formals formals(const FunctionPrototypeSyntax& prototype) {
        Formals out;
        auto dir = PortDir::In;
        if (prototype.portList) {
            for (const auto* base : prototype.portList->ports) {
                const auto* port = base->as_if<FunctionPortSyntax>();
                if (!port)
                    continue;
                if (port->direction)
                    dir = port_dir(port->direction.valueText());
                out.emplace_back(port->declarator->name.valueText(), dir);
            }
        }
        return out;
    }

    static Formals formals(const FunctionDeclarationSyntax& subroutine) {
        auto out = formals(*subroutine.prototype);
        auto dir = PortDir::In;
        for (const auto* item : subroutine.items) {
            const auto* port = item->as_if<PortDeclarationSyntax>();
            if (!port)
                continue;
            if (const auto* variable = port->header->as_if<VariablePortHeaderSyntax>())
                dir = port_dir(variable->direction.valueText());
            for (const auto* declarator : port->declarators)
                out.emplace_back(declarator->name.valueText(), dir);
        }
        return out;
    }

    /// The nets of the module a call of @p symbol reads and writes by itself.
    const Access& effects(const Symbol& symbol) {
        const auto [it, added] = effects_.try_emplace(symbol.subroutine);
        if (!added)
            return it->second;
        // Everything it reaches, itself and each other subroutine once.
        Access all;
        std::set<const FunctionDeclarationSyntax*> seen{symbol.subroutine};
        std::vector<const Symbol*> open{&symbol};
        while (!open.empty()) {
            const auto& [access, calls] = own_effects(*open.back());
            open.pop_back();
            all.add(access);
            for (const auto* call : calls)
                if (seen.insert(call->subroutine).second)
                    open.push_back(call);
        }
        return effects_[symbol.subroutine] = std::move(all);
    }

    struct OwnEffects {
        Access access;
        std::vector<const Symbol*> calls;
    };

    /// Without those of the subroutines it calls.
    const OwnEffects& own_effects(const Symbol& symbol) {
        const auto& subroutine = *symbol.subroutine;
        const auto [it, added] = own_effects_.try_emplace(&subroutine);
        if (!added)
            return it->second;
        Scope local{.passing = true};
        local.parent = symbol.scope;
        if (const auto name = plain_identifier(subroutine.prototype->name); !name.empty())
            local.names.try_emplace(name);
        for (const auto& [name, dir] : formals(subroutine))
            local.names.try_emplace(name);
        OwnEffects found;
        CodeReader reader(*this, local, found.access);
        reader.calls = &found.calls;
        for (const auto* item : subroutine.items) {
            if (const auto* declaration = item->as_if<DataDeclarationSyntax>())
                reader.declare_locals(local, *declaration);
            else if (const auto* parameter = item->as_if<ParameterDeclarationStatementSyntax>())
                declare_parameters(local, *parameter->parameter);
            else if (!item->as_if<MemberSyntax>())
                item->visit(reader);
        }
        return own_effects_[&subroutine] = std::move(found);
    }

    // ── Blocks and pins ──────────────────────────────────────────────────────

    void add_pin(Pin pin) {
        // An output that its module also uses as a clock is where the clock
        // comes from, not one more user of it.
        if (pin.dir == PinDir::Out)
            pin.roles = 0;
        const auto key = std::tuple(pin.block, pin.net, pin.dir, pin.name, pin.text);
        const auto [it, added] = pin_index_.try_emplace(key, out_.pins.size());
        if (added)
            out_.pins.push_back(std::move(pin));
        else
            out_.pins[it->second].roles |= pin.roles;
    }

    int logic_block(BlockKind kind, const std::string& name, const std::string& type, int line) {
        const auto [it, added] = logic_.try_emplace({kind, type}, int(out_.blocks.size()));
        if (added) {
            Block block;
            block.kind = kind;
            block.name = name;
            if (kind == BlockKind::Registers && ++register_groups_ > 1)
                block.name += std::to_string(register_groups_);
            block.type = type;
            block.line = line;
            out_.blocks.push_back(std::move(block));
        }
        return it->second;
    }

    int comb_block(int line, const char* what) {
        ++comb_items_[what];
        return logic_block(BlockKind::Comb, "comb", "", line);
    }

    void add_access(int block, const Access& access) {
        for (const int net : access.unknown)
            add_pin({.block = block, .net = net, .dir = PinDir::Unknown});
        for (const int net : access.reads)
            if (!access.unknown.contains(net))
                add_pin({.block = block, .net = net, .dir = PinDir::In});
        for (const int net : access.writes)
            add_pin({.block = block, .net = net, .dir = PinDir::Out});
    }

    struct Alias {
        int target, source, line;
    };

    void assign(const ExpressionSyntax& left, const ExpressionSyntax& right, const Scope& scope,
                bool plain, int line) {
        // `assign a = b;` in the scope that declares a is one wire with two
        // names.  In a generate branch of its own it is there only sometimes.
        const auto target = plain_identifier(&left);
        const auto source = plain_identifier(&right);
        if (plain && !target.empty() && !source.empty()) {
            const auto own = scope.names.find(target);
            const auto* from = lookup(source, &scope);
            if (own != scope.names.end() && own->second.kind == Symbol::Kind::Net && from &&
                from->kind == Symbol::Kind::Net) {
                aliases_.push_back({own->second.index, from->index, line});
                return;
            }
        }
        Access access;
        CodeReader reader(*this, scope, access);
        reader.write(left);
        right.visit(reader);
        add_access(comb_block(line, "assign"), access);
    }

    /// `.p(expr)` in an ANSI header: the port and expr are joined.
    void connect_inner_port(int port, const ExpressionSyntax& inner) {
        const auto dir = out_.nets[size_t(port)].port;
        const auto* symbol = lookup(plain_identifier(&inner), &top_);
        if (symbol && symbol->kind == Symbol::Kind::Net && symbol->index != port &&
            (dir == PortDir::In || dir == PortDir::Out)) {
            const int line = out_.nets[size_t(port)].line;
            aliases_.push_back(dir == PortDir::In ? Alias{symbol->index, port, line}
                                                  : Alias{port, symbol->index, line});
            return;
        }
        Access access;
        CodeReader reader(*this, top_, access);
        if (dir == PortDir::Out)
            inner.visit(reader);
        else
            reader.write(inner);
        (dir == PortDir::Out ? access.writes : access.reads).insert(port);
        add_access(comb_block(out_.nets[size_t(port)].line, "assign"), access);
    }

    void read(const SyntaxList<MemberSyntax>& members, const Scope& scope) {
        for (const auto* member : members)
            read(*member, scope);
    }

    void read_branch(const SyntaxNode& body, const Scope& scope) {
        const auto it = scope_of_.find(&body);
        const auto& inner = it == scope_of_.end() ? scope : *it->second;
        if (const auto* block = body.as_if<GenerateBlockSyntax>())
            read(block->members, inner);
        else if (const auto* member = body.as_if<MemberSyntax>())
            read(*member, inner);
    }

    void not_drawn(const char* what, const MemberSyntax& member) {
        not_drawn_[what].push_back(design_.line_of(member.getFirstToken()));
    }

    void read(const MemberSyntax& member, const Scope& scope) {
        switch (member.kind) {
            case SyntaxKind::ContinuousAssign: {
                const auto& statement = member.as<ContinuousAssignSyntax>();
                const bool plain = !statement.strength && !statement.delay;
                for (const auto* expr : statement.assignments)
                    if (const auto* pair = expr->as_if<BinaryExpressionSyntax>())
                        assign(*pair->left, *pair->right, scope, plain,
                               design_.line_of(expr->getFirstToken()));
                return;
            }
            case SyntaxKind::NetDeclaration: {
                const auto& declaration = member.as<NetDeclarationSyntax>();
                for (const auto* declarator : declaration.declarators)
                    if (declarator->initializer)
                        initialize(*declarator, scope, !declaration.strength && !declaration.delay);
                return;
            }
            case SyntaxKind::DataDeclaration:
                read_initial_values(member.as<DataDeclarationSyntax>(), scope);
                return;
            case SyntaxKind::AlwaysBlock:
            case SyntaxKind::AlwaysFFBlock:
            case SyntaxKind::AlwaysCombBlock:
            case SyntaxKind::AlwaysLatchBlock:
            case SyntaxKind::InitialBlock:
            case SyntaxKind::FinalBlock:
                read_process(member.as<ProceduralBlockSyntax>(), scope);
                return;
            case SyntaxKind::HierarchyInstantiation:
                for (const auto* instance : member.as<HierarchyInstantiationSyntax>().instances)
                    read_instance(*instance, scope);
                return;
            case SyntaxKind::PrimitiveInstantiation:
                read_gates(member.as<PrimitiveInstantiationSyntax>(), scope);
                return;
            case SyntaxKind::GenerateRegion:
                read(member.as<GenerateRegionSyntax>().members, scope);
                return;
            case SyntaxKind::GenerateBlock:
                read_branch(member, scope);
                return;
            case SyntaxKind::LoopGenerate:
                read_branch(*member.as<LoopGenerateSyntax>().block, scope);
                return;
            case SyntaxKind::IfGenerate: {
                const auto& conditional = member.as<IfGenerateSyntax>();
                read_branch(*conditional.block, scope);
                if (conditional.elseClause)
                    read_branch(*conditional.elseClause->clause, scope);
                return;
            }
            case SyntaxKind::CaseGenerate:
                for (const auto* item : member.as<CaseGenerateSyntax>().items) {
                    if (const auto* standard = item->as_if<StandardCaseItemSyntax>())
                        read_branch(*standard->clause, scope);
                    else if (const auto* fallback = item->as_if<DefaultCaseItemSyntax>())
                        read_branch(*fallback->clause, scope);
                }
                return;
            case SyntaxKind::BindDirective: not_drawn("bind", member); return;
            case SyntaxKind::NetAlias: not_drawn("alias", member); return;
            case SyntaxKind::CheckerInstantiation: not_drawn("checker", member); return;
            case SyntaxKind::ClockingDeclaration: not_drawn("clocking block", member); return;
            case SyntaxKind::ModuleDeclaration:
            case SyntaxKind::InterfaceDeclaration:
            case SyntaxKind::ProgramDeclaration:
                not_drawn("what a nested module shares with this one", member);
                return;
            case SyntaxKind::UserDefinedNetDeclaration:
                for (const auto* declarator :
                     member.as<UserDefinedNetDeclarationSyntax>().declarators)
                    if (declarator->initializer)
                        initialize(*declarator, scope, false);
                return;
            default: return;
        }
    }

    void initialize(const DeclaratorSyntax& declarator, const Scope& scope, bool plain) {
        const auto it = scope.names.find(declarator.name.valueText());
        if (it == scope.names.end() || it->second.kind != Symbol::Kind::Net)
            return;
        const auto& value = *declarator.initializer->expr;
        const int line = design_.line_of(declarator.name);
        const auto* from = lookup(plain_identifier(&value), &scope);
        if (plain && from && from->kind == Symbol::Kind::Net) {
            aliases_.push_back({it->second.index, from->index, line});
            return;
        }
        Access access;
        CodeReader reader(*this, scope, access);
        value.visit(reader);
        access.writes.insert(it->second.index);
        add_access(comb_block(line, "assign"), access);
    }

    std::unordered_set<std::string_view> nettypes_; ///< `nettype real rn;`

    /// `logic a = b;` copies b once, at time zero.
    void read_initial_values(const DataDeclarationSyntax& declaration, const Scope& scope) {
        const auto* type = declaration.type->as_if<NamedTypeSyntax>();
        if (type && nettypes_.contains(plain_identifier(type->name))) {
            // A net, which follows its value; it parses like a variable.
            for (const auto* declarator : declaration.declarators)
                if (declarator->initializer)
                    initialize(*declarator, scope, true);
            return;
        }
        for (const auto* declarator : declaration.declarators) {
            const auto it = scope.names.find(declarator->name.valueText());
            if (!declarator->initializer || it == scope.names.end() ||
                it->second.kind != Symbol::Kind::Net)
                continue;
            Access access;
            CodeReader reader(*this, scope, access);
            declarator->initializer->expr->visit(reader);
            if (access.reads.empty())
                continue; // a constant: Net::constant says so
            access.writes.insert(it->second.index);
            add_access(logic_block(BlockKind::Procedural, "initial", "initial, final, delays",
                                   design_.line_of(declarator->name)),
                       access);
        }
    }

    int event_net(const ExpressionSyntax& expr, const Scope& scope) {
        Access found;
        CodeReader reader(*this, scope, found);
        const auto* select = expr.as_if<IdentifierSelectNameSyntax>();
        if (select) { // clk[i]: the index is no clock
            const NamePart part{select->identifier.valueText(), nullptr};
            const auto nets = nets_of({&part, 1}, scope, false);
            return nets.size() == 1 ? nets[0] : -1;
        }
        expr.visit(reader);
        return found.reads.size() == 1 ? *found.reads.begin() : -1;
    }

    void read_process(const ProceduralBlockSyntax& process, const Scope& scope) {
        const auto clocking = read_clocking(process, [&](std::string_view name) {
            const auto* symbol = lookup(name, &scope);
            return symbol && (symbol->kind == Symbol::Kind::Net ||
                              symbol->kind == Symbol::Kind::Instance ||
                              symbol->kind == Symbol::Kind::Outside);
        });
        const int line = design_.line_of(process.keyword);
        Access access;
        CodeReader reader(*this, scope, access);
        if (clocking.edges.empty()) {
            const auto* timed = process.statement->as_if<TimingControlStatementSyntax>();
            const bool waits = timed && !timed->timingControl->as_if<EventControlSyntax>() &&
                               !timed->timingControl->as_if<ImplicitEventControlSyntax>() &&
                               !timed->timingControl->as_if<EventControlWithExpressionSyntax>();
            int block = -1;
            if (process.kind == SyntaxKind::AlwaysLatchBlock)
                block = logic_block(BlockKind::Latches, "latches", "always_latch", line);
            else if (process.kind == SyntaxKind::AlwaysCombBlock ||
                     (process.kind == SyntaxKind::AlwaysBlock && timed && !waits))
                block = comb_block(line, "always");
            else if (process.kind == SyntaxKind::AlwaysFFBlock) // no edge: half typed
                block = logic_block(BlockKind::Registers, "regs", "clock not written", line);
            else
                block = logic_block(BlockKind::Procedural, "initial", "initial, final, delays",
                                    line);
            // The list of `always @(a or b)` only says when to look.
            if (timed && !waits)
                timed->statement->visit(reader);
            else
                process.statement->visit(reader);
            add_access(block, access);
            return;
        }

        std::string type = "@(";
        for (const auto& edge : clocking.edges)
            type += std::string(type.size() > 2 ? ", " : "") +
                    (edge.posedge && edge.negedge ? "edge "
                     : edge.posedge               ? "posedge "
                                                  : "negedge ") +
                    compact_text(*edge.expr);
        for (const auto* condition : clocking.conditions) {
            type += " iff " + compact_text(*condition);
            condition->visit(reader);
        }
        type += ")";
        // Two generate branches may each have a `clk` of their own.
        std::string key = type;
        std::vector<Pin> edges;
        for (const auto& edge : clocking.edges) {
            const int net = event_net(*edge.expr, scope);
            key += "#" + std::to_string(net);
            if (net < 0)
                continue;
            uint8_t role = 0;
            if (clocking.clock && clocking.clock->expr == edge.expr)
                role = uint8_t((edge.posedge ? kClockPosedge : 0) |
                               (edge.negedge ? kClockNegedge : 0));
            for (const auto& reset : clocking.resets)
                if (reset.expr == edge.expr) {
                    role = uint8_t((edge.posedge ? kResetHigh : 0) |
                                   (edge.negedge ? kResetLow : 0) | (reset.loads ? kResetLoads : 0) |
                                   (reset.contradicts ? kResetContradicts : 0));
                    reader.resets.insert(compact_text(*edge.expr));
                }
            // `bus.clk` leaves the rest of bus to be read as data.
            edges.push_back({.net = net,
                             .dir = PinDir::In,
                             .text = plain_identifier(edge.expr).empty() ? compact_text(*edge.expr)
                                                                         : std::string{},
                             .roles = role});
        }
        const int block = logic_block(BlockKind::Registers, "regs", key, line);
        auto& entry = out_.blocks[size_t(block)];
        if (entry.def_line == 0) {
            entry.def_line = line; // marks it as named
            register_types_[block] = type;
            if (!clocking.clock)
                entry.marks.push_back("which edge is the clock is not clear");
        }
        for (auto& pin : edges) {
            pin.block = block;
            add_pin(std::move(pin));
        }
        reader.clocking = &clocking;
        if (clocking.body)
            clocking.body->visit(reader);
        // A whole net that is clock and data too keeps its one pin.
        add_access(block, access);
    }

    void read_gates(const PrimitiveInstantiationSyntax& statement, const Scope& scope) {
        const auto type = statement.type.valueText();
        for (const auto* gate : statement.instances) {
            std::vector<const ExpressionSyntax*> terminals;
            for (const auto* connection : gate->connections)
                if (const auto* ordered = connection->as_if<OrderedPortConnectionSyntax>())
                    terminals.push_back(connection_expression(ordered->expr));
            Access access;
            CodeReader reader(*this, scope, access);
            const bool passes = type.starts_with("tran") || type.starts_with("rtran");
            for (size_t i = 0; i < terminals.size(); ++i) {
                if (!terminals[i])
                    continue;
                const bool pull = type == "pullup" || type == "pulldown";
                const bool drives = type == "buf" || type == "not" ? i + 1 < terminals.size() || pull
                                                                   : i == 0 || (passes && i == 1);
                if (drives)
                    reader.write(*terminals[i]);
                if (!drives || (passes && i <= 1))
                    terminals[i]->visit(reader);
            }
            add_access(comb_block(design_.line_of(statement.type), "gate"), access);
        }
    }

    // ── Instances ────────────────────────────────────────────────────────────

    /// std::all_of is ambiguous over slang's separated lists with libstdc++.
    template <typename List, typename Fn> static bool every(const List& list, Fn&& fn) {
        for (const auto* item : list)
            if (!fn(*item))
                return false;
        return true;
    }

    static bool can_be_driven(const ExpressionSyntax& expr) {
        if (expr.as_if<NameSyntax>() || expr.as_if<MemberAccessExpressionSyntax>() ||
            expr.as_if<ElementSelectExpressionSyntax>() ||
            expr.as_if<StreamingConcatenationExpressionSyntax>())
            return true;
        if (const auto* paren = expr.as_if<ParenthesizedExpressionSyntax>())
            return can_be_driven(*paren->expression);
        if (const auto* list = expr.as_if<ConcatenationExpressionSyntax>())
            return every(list->expressions, [](const auto& part) { return can_be_driven(part); });
        if (const auto* pattern = expr.as_if<AssignmentPatternExpressionSyntax>()) {
            if (const auto* items = pattern->pattern->as_if<SimpleAssignmentPatternSyntax>())
                return every(items->items, [](const auto& part) { return can_be_driven(part); });
            if (const auto* keyed = pattern->pattern->as_if<StructuredAssignmentPatternSyntax>())
                return every(keyed->items,
                             [](const auto& item) { return can_be_driven(*item.expr); });
        }
        return false;
    }

    void connect(int block, const std::string& pin, PinDir dir, const PropertyExprSyntax& expr,
                 const Scope& scope, uint8_t roles) {
        const auto* value = connection_expression(&expr);
        const auto text = compact_text(expr);
        const bool whole = !plain_identifier(value).empty();
        const bool select = value && (value->as_if<IdentifierSelectNameSyntax>() ||
                                      value->as_if<ScopedNameSyntax>());
        // Only a signal can be driven, so `a & b` tells the direction.
        if (value && dir != PinDir::In && !can_be_driven(*value))
            dir = PinDir::In;

        Access access;
        CodeReader reader(*this, scope, access);
        std::set<int> nets;
        if (dir == PinDir::In || !value) {
            expr.visit(reader);
            nets = access.reads;
        } else {
            reader.write(*value);
            nets = access.writes;
            // The index of `.q(bus[i])` picks the bit; it does not reach the pin.
            if (!access.reads.empty()) {
                Access index;
                index.reads = access.reads;
                add_access(comb_block(out_.blocks[size_t(block)].line, "index"), index);
            }
        }
        if (nets.empty()) {
            out_.blocks[size_t(block)].tied.push_back(pin + "=" + text);
            return;
        }
        for (const int net : nets)
            add_pin({.block = block,
                     .net = net,
                     .dir = dir,
                     .name = pin,
                     .text = whole ? std::string{} : text,
                     .roles = whole || select ? roles : uint8_t{0}});
    }

    /// Connects @p pin to the signal of its name, as `.pin` and `.*` do.
    bool connect_by_name(int block, const std::string& pin, PinDir dir, const Scope& scope,
                         uint8_t roles, bool must_exist) {
        const NamePart part{pin, nullptr};
        const auto* symbol = lookup(pin, &scope);
        if (!symbol && !must_exist && !imported(pin))
            return false;
        const auto nets = nets_of({&part, 1}, scope, dir != PinDir::In);
        if (nets.empty())
            out_.blocks[size_t(block)].tied.push_back(pin + "=" + pin);
        for (const int net : nets)
            add_pin({.block = block, .net = net, .dir = dir, .name = pin, .roles = roles});
        return true;
    }

    void read_instance(const HierarchicalInstanceSyntax& instance, const Scope& scope) {
        const int block = block_of_.at(&instance);
        const auto type = out_.blocks[size_t(block)].type;
        const auto* child = design_.find(type);
        const bool ordered_known = child && child->order.status == PortOrderStatus::Known;

        std::unordered_set<std::string> connected;
        bool wildcard = false;
        bool positional = false;
        size_t position = 0;
        const auto problem = [&](const std::string& text) {
            problems_.push_back(out_.blocks[size_t(block)].name + ": " + text);
        };
        const auto dir_of = [&](const std::string& pin) {
            const auto* port = child ? child->port(pin) : nullptr;
            return port ? pin_dir(port->dir) : PinDir::Unknown;
        };

        for (const auto* connection : instance.connections) {
            if (const auto* named = connection->as_if<NamedPortConnectionSyntax>()) {
                const auto pin = text_of(named->name);
                if (pin.empty())
                    continue;
                connected.insert(pin);
                if (child && !child->port(pin) &&
                    std::none_of(child->order.slots.begin(), child->order.slots.end(),
                                 [&](const auto& slot) { return bare_port_name(slot.name) == pin; }))
                    problem("module " + type + " has no port " + pin);
                const auto roles = design_.roles(type, pin);
                if (!named->openParen)
                    connect_by_name(block, pin, dir_of(pin), scope, roles, true);
                else if (named->expr)
                    connect(block, pin, dir_of(pin), *named->expr, scope, roles);
                else
                    open_pin(block, pin, dir_of(pin));
            } else if (const auto* ordered = connection->as_if<OrderedPortConnectionSyntax>()) {
                positional = true;
                std::string pin = "#" + std::to_string(position + 1);
                PinDir dir = PinDir::Unknown;
                if (ordered_known && position < child->order.slots.size() &&
                    !child->order.slots[position].name.empty()) {
                    pin = std::string(bare_port_name(child->order.slots[position].name));
                    dir = dir_of(pin);
                    connected.insert(pin);
                } else if (ordered_known && position >= child->order.slots.size()) {
                    problem("more connections than module " + type + " has ports");
                }
                connect(block, pin, dir, *ordered->expr, scope,
                        dir == PinDir::Unknown ? uint8_t{0} : design_.roles(type, pin));
                ++position;
            } else if (connection->as_if<WildcardPortConnectionSyntax>()) {
                wildcard = true;
            } else {
                ++position; // left open; listed below
            }
        }
        if (positional && child && !ordered_known)
            problem("the port order of " + type +
                    " is not certain, so #1, #2, .. are positions, not ports");
        if (!child) {
            if (wildcard)
                problem("what .* connects is not known");
            return;
        }
        if (positional && !ordered_known)
            return;
        for (const auto& port : child->ports) {
            if (connected.contains(port.name))
                continue;
            // The inner name of a port that has another one outside.
            if (ordered_known &&
                std::none_of(child->order.slots.begin(), child->order.slots.end(),
                             [&](const auto& slot) { return bare_port_name(slot.name) == port.name; }))
                continue;
            const auto dir = pin_dir(port.dir);
            if (wildcard && connect_by_name(block, port.name, dir, scope,
                                            design_.roles(type, port.name), false))
                continue;
            if (!port.has_default)
                open_pin(block, port.name, dir);
        }
    }

    void open_pin(int block, const std::string& pin, PinDir dir) {
        auto& entry = out_.blocks[size_t(block)];
        (dir == PinDir::In ? entry.open_inputs : entry.open_others).push_back(pin);
    }

    // ── After everything is read ─────────────────────────────────────────────

    void link_aliases() {
        std::unordered_map<int, int> drivers;
        for (const auto& pin : out_.pins)
            if (pin.dir != PinDir::In)
                ++drivers[pin.net];
        for (const auto& alias : aliases_)
            ++drivers[alias.target];
        for (const auto& [target, source, line] : aliases_) {
            auto& net = out_.nets[size_t(target)];
            const auto& from = out_.nets[size_t(source)];
            const bool one_wire = drivers[target] == 1 && net.range == from.range &&
                                  (net.port == PortDir::None || net.port == PortDir::Out) &&
                                  out_.root(source) != target;
            if (one_wire) {
                net.source = source;
                continue;
            }
            Access access;
            access.reads.insert(source);
            access.writes.insert(target);
            add_access(comb_block(line, "assign"), access);
        }
        if (const auto it = logic_.find({BlockKind::Comb, ""}); it != logic_.end()) {
            std::string type;
            for (const auto& [what, count] : comb_items_) {
                if (std::string_view(what) == "index")
                    continue;
                type += (type.empty() ? "" : ", ") + std::to_string(count) + " " + what;
            }
            out_.blocks[size_t(it->second)].type = type;
        }
        for (const auto& [block, type] : register_types_) {
            out_.blocks[size_t(block)].type = type;
            out_.blocks[size_t(block)].def_line = 0;
        }
    }

    /// An undeclared name that joins pins is an implicit net.  One that is only
    /// read is more likely a constant of a file that is not indexed: it is
    /// named, not drawn.
    void settle_undeclared() {
        std::set<int> gone;
        std::unordered_map<int, std::pair<int, bool>> uses; // whole pins, driven
        for (const auto& pin : out_.pins) {
            if (out_.nets[size_t(pin.net)].declared)
                continue;
            auto& [whole, driven] = uses[pin.net];
            driven = driven || pin.dir != PinDir::In;
            whole += !pin.name.empty() && pin.text.empty();
        }
        for (const auto& [name, net] : undeclared_) {
            const auto [whole, driven] = uses[net];
            const bool simple = name.find('.') == std::string::npos;
            if (driven || (simple && whole >= 2))
                continue;
            gone.insert(net);
            unknown_names_.push_back(name);
        }
        if (gone.empty())
            return;
        std::erase_if(out_.pins, [&](const Pin& pin) {
            if (!gone.contains(pin.net))
                return false;
            if (!pin.name.empty()) {
                const auto& name = out_.nets[size_t(pin.net)].name;
                out_.blocks[size_t(pin.block)].tied.push_back(
                    pin.name + "=" + (pin.text.empty() ? name : pin.text) + "?");
            }
            return true;
        });
    }

    /// The one clock of the registers that alone drive @p net, or -1.
    int domain_of(int net) const {
        int clock = -1;
        bool driven = false;
        net = out_.root(net);
        if (out_.nets[size_t(net)].port != PortDir::None &&
            out_.nets[size_t(net)].port != PortDir::Out)
            return -1;
        for (const int index : pins_of_[size_t(net)]) {
            const auto& pin = out_.pins[size_t(index)];
            if (pin.dir == PinDir::In)
                continue;
            if (pin.dir != PinDir::Out ||
                out_.blocks[size_t(pin.block)].kind != BlockKind::Registers)
                return -1;
            const int own = clock_of(pin.block);
            if (own < 0 || (driven && own != clock))
                return -1;
            clock = own;
            driven = true;
        }
        return clock;
    }

    int clock_of(int block) const {
        for (const int index : pins_on_[size_t(block)])
            if (out_.pins[size_t(index)].roles & (kClockPosedge | kClockNegedge))
                return out_.root(out_.pins[size_t(index)].net);
        return -1;
    }

    /// Logic that reads a wire by both of its names has one pin on it.
    void merge_pins() {
        std::map<std::tuple<int, int, PinDir>, size_t> seen;
        std::vector<Pin> pins;
        for (auto& pin : out_.pins) {
            if (pin.name.empty() && pin.text.empty()) {
                const auto [it, added] =
                    seen.try_emplace({pin.block, out_.root(pin.net), pin.dir}, pins.size());
                if (!added) {
                    pins[it->second].roles |= pin.roles;
                    continue;
                }
            }
            pins.push_back(std::move(pin));
        }
        out_.pins = std::move(pins);
    }

    void index_pins() {
        pins_of_.resize(out_.nets.size());
        pins_on_.resize(out_.blocks.size());
        for (size_t i = 0; i < out_.pins.size(); ++i) {
            pins_of_[size_t(out_.root(out_.pins[i].net))].push_back(int(i));
            pins_on_[size_t(out_.pins[i].block)].push_back(int(i));
        }
    }

    /// Whether a clock comes from outside.  One made here, by a gate, a
    /// divider or a PLL, may be another clock or the same one with another name.
    bool independent(int clock) const {
        return clock >= 0 && (out_.nets[size_t(clock)].port == PortDir::In ||
                              out_.nets[size_t(clock)].port == PortDir::InOut);
    }

    /// The flops are a fact, and so is the clock their source is registered
    /// on.  That they are there to synchronize is not: it is asked of one bit
    /// between two clocks, and never of a bus, which two flops do not make safe.
    void mark_chain(Block& block, const std::string& depth, int source, int clock,
                    const std::string& ends) const {
        const int from = source < 0 ? -1 : domain_of(source);
        const bool crosses = independent(from) && independent(clock) && from != clock;
        block.marks.push_back(depth + " flops in a row" +
                              (crosses ? ": " + out_.nets[size_t(from)].name + " -> " +
                                             out_.nets[size_t(clock)].name
                                       : std::string{}) +
                              ends);
        if (crosses && out_.nets[size_t(source)].declared && !out_.nets[size_t(source)].bus)
            block.marks.push_back("synchronizer?" + ends);
    }

    static const char* fifo_mark(ModulePattern pattern) {
        switch (pattern) {
            case ModulePattern::Fifo: return "FIFO";
            case ModulePattern::AsyncFifo: return "FIFO, two clocks";
            case ModulePattern::HasFifo: return "has a FIFO";
            case ModulePattern::HasAsyncFifo: return "has a FIFO, two clocks";
            default: return nullptr;
        }
    }

    int pin_net(int block, const std::string& name) const {
        for (const int index : pins_on_[size_t(block)]) {
            const auto& pin = out_.pins[size_t(index)];
            if (pin.name == name && pin.text.empty())
                return pin.net;
        }
        return -1;
    }

    void mark_shapes() {
        for (size_t i = 0; i < out_.blocks.size(); ++i) {
            auto& block = out_.blocks[i];
            if (block.kind != BlockKind::Instance)
                continue;
            const auto* child = design_.find(block.type);
            if (!child)
                continue;
            const auto& facts = child->facts;
            if (const auto* mark = fifo_mark(facts.pattern)) {
                block.marks.push_back(mark);
            } else if (facts.pattern == ModulePattern::FlopChain) {
                const int clock = pin_net(int(i), facts.chain_clock);
                mark_chain(block, facts.depth, pin_net(int(i), facts.chain_in),
                           clock < 0 ? -1 : out_.root(clock), {});
            }
        }
        const auto facts = read_module_facts(node_);
        if (const auto* mark = fifo_mark(facts.pattern))
            out_.marks.push_back(mark);

        const auto net_named = [&](const std::string& name) {
            const auto it = top_.names.find(name);
            return it != top_.names.end() && it->second.kind == Symbol::Kind::Net
                       ? it->second.index
                       : -1;
        };
        for (const auto& chain : read_flop_chains(node_)) {
            const int clock = net_named(chain.clock);
            const int source = net_named(chain.in);
            if (clock < 0 || source < 0)
                continue;
            const int last = net_named(chain.last);
            if (last < 0)
                continue;
            for (const int index : pins_of_[size_t(out_.root(last))]) { // where the chain ends
                const auto& pin = out_.pins[size_t(index)];
                auto& block = out_.blocks[size_t(pin.block)];
                if (block.kind == BlockKind::Registers && pin.dir == PinDir::Out) {
                    mark_chain(block, chain.depth, source, out_.root(clock),
                               " (" + chain.in + " to " + chain.out + ")");
                    break;
                }
            }
        }
    }

    static std::string line_list(std::vector<int> lines) {
        std::sort(lines.begin(), lines.end());
        lines.erase(std::unique(lines.begin(), lines.end()), lines.end());
        std::string out = lines.size() > 1 ? "lines " : "line ";
        for (size_t i = 0; i < lines.size() && i < 5; ++i)
            out += (i ? ", " : "") + std::to_string(lines[i]);
        if (lines.size() > 5)
            out += " and " + std::to_string(lines.size() - 5) + " more";
        return out;
    }

    void add_notes() {
        std::vector<int> broken;
        const auto begin = offset_in_buffer(sm_, node_.getFirstToken().location(), buffer_);
        const auto end = offset_in_buffer(sm_, node_.getLastToken().range().end(), buffer_);
        for (const auto error : errors_) {
            const auto at = offset_in_buffer(sm_, error, buffer_);
            if (at && begin && end && *begin <= *at && *at <= *end)
                broken.push_back(int(sm_.getFileLineNumber(sm_.getFullyExpandedLoc(error))));
        }
        if (!broken.empty())
            out_.notes.push_back("syntax error at " + line_list(broken) +
                                 ": wires near it may be missing");

        std::set<std::string> missing;
        for (const auto& block : out_.blocks)
            if (!block.resolved)
                missing.insert(block.type);
        if (!missing.empty())
            out_.notes.push_back("module not found: " + join(missing) +
                                 "; the directions of its pins are not known (-?-)");
        for (const auto& problem : problems_)
            out_.notes.push_back(problem);
        if (!unknown_names_.empty())
            out_.notes.push_back("not declared in this file or an indexed package: " +
                                 join(unknown_names_));

        note_shared_elements();
        if (!outside_.empty())
            out_.notes.push_back("signals from outside the module, not drawn: " + join(outside_));
        if (!unknown_calls_.empty())
            out_.notes.push_back("what these do with their arguments is not known (-?-): " +
                                 join(unknown_calls_));
        for (const SyntaxNode* around = node_.parent; around; around = around->parent)
            if (around->as_if<ModuleDeclarationSyntax>()) {
                out_.notes.push_back("nested: names of the module around it are not resolved");
                break;
            }

        std::vector<int> skipped;
        bool first = true;
        for (auto it = node_.tokens_begin(); it != node_.tokens_end(); ++it) {
            if (!std::exchange(first, false)) // what is before the module is not in it
                for (const auto location : skipped_branches(*it))
                    skipped.push_back(int(sm_.getFileLineNumber(sm_.getFullyExpandedLoc(location))));
        }
        if (!skipped.empty())
            out_.notes.push_back("code an `ifdef leaves out is not drawn: " + line_list(skipped));
        for (const auto& [what, lines] : not_drawn_)
            out_.notes.push_back(std::string(what) + " is not drawn: " + line_list(lines));
    }

    template <typename Names> static std::string join(const Names& names) {
        std::string out;
        size_t count = 0;
        for (const auto& name : names) {
            if (count == 8) {
                out += " and " + std::to_string(names.size() - count) + " more";
                break;
            }
            out += (count++ ? ", " : "") + name;
        }
        return out;
    }

    Design& design_;
    const ModuleDeclarationSyntax& node_;
    const SourceManager& sm_;
    const std::vector<SourceLocation>& errors_;
    BufferID buffer_;
    Module out_;
    Scope top_;
    std::deque<std::string> names_;
    std::vector<std::unique_ptr<Scope>> scopes_;
    std::unordered_map<const SyntaxNode*, const Scope*> scope_of_;
    std::vector<std::pair<int, const ExpressionSyntax*>> inner_ports_;
    std::vector<std::string> packages_; ///< imported with `*`
    std::unordered_map<std::string_view, std::string> imported_from_; ///< by name
    std::set<int> interfaces_; ///< nets that are interface ports
    std::set<std::string> outside_;
    std::set<std::string> unknown_calls_;
    std::unordered_map<const HierarchicalInstanceSyntax*, int> block_of_;
    std::map<std::string, int> instance_nets_;
    std::map<int, std::vector<Element>> elements_; ///< by block
    std::unordered_map<int, size_t> element_of_;   ///< by net: its place in there
    std::vector<const Scope*> block_scopes_;       ///< where each block is declared
    std::unordered_map<int, std::string> array_names_; ///< by block, without the dimensions
    std::span<const NamePart> path_; ///< the name nets_of() looks up, and from where
    const Scope* path_scope_{nullptr};
    std::map<std::string, int> undeclared_;
    std::unordered_map<const FunctionDeclarationSyntax*, Access> effects_;
    std::unordered_map<const FunctionDeclarationSyntax*, OwnEffects> own_effects_;
    std::map<std::tuple<int, int, PinDir, std::string, std::string>, size_t> pin_index_;
    std::map<std::pair<BlockKind, std::string>, int> logic_;
    std::map<std::string, int> comb_items_;
    std::map<int, std::string> register_types_;
    std::vector<Alias> aliases_;
    std::vector<std::vector<int>> pins_of_; ///< of the net at the head of the assigns
    std::vector<std::vector<int>> pins_on_; ///< of a block
    int register_groups_{0};
    std::vector<std::string> problems_;
    std::vector<std::string> unknown_names_;
    std::map<std::string, std::vector<int>> not_drawn_;
};

} // namespace

std::vector<Module> read_modules(const Analyzer& analyzer, const DocumentState& state) {
    std::vector<Module> out;
    if (!state.tree)
        return out;
    const auto& tree = *state.tree;
    const auto& sm = tree.sourceManager();
    const auto buffers = tree.getSourceBufferIds();
    if (buffers.empty())
        return out;
    const auto buffer = buffers.front();
    Design design(analyzer, state);
    const auto errors = parse_error_locations(tree);

    // What the file declares outside its modules: constants, types, functions.
    Scope unit;
    std::vector<const PackageImportDeclarationSyntax*> imports;
    if (const auto* root = tree.root().as_if<CompilationUnitSyntax>()) {
        for (const auto* member : root->members) {
            if (const auto* parameter = member->as_if<ParameterDeclarationStatementSyntax>()) {
                if (const auto* values = parameter->parameter->as_if<ParameterDeclarationSyntax>())
                    for (const auto* declarator : values->declarators)
                        unit.names.try_emplace(declarator->name.valueText());
            } else if (const auto* type = member->as_if<TypedefDeclarationSyntax>()) {
                unit.names.try_emplace(type->name.valueText());
                if (const auto* list = type->type->as_if<EnumTypeSyntax>())
                    for (const auto* name : list->members)
                        unit.names.try_emplace(name->name.valueText());
            } else if (const auto* function = member->as_if<FunctionDeclarationSyntax>()) {
                unit.names.try_emplace(plain_identifier(function->prototype->name),
                                       Symbol{.kind = Symbol::Kind::Subroutine,
                                              .scope = &unit,
                                              .subroutine = function});
            } else if (const auto* import = member->as_if<PackageImportDeclarationSyntax>()) {
                imports.push_back(import);
            } else if (const auto* data = member->as_if<DataDeclarationSyntax>()) {
                const bool is_const = std::any_of(
                    data->modifiers.begin(), data->modifiers.end(),
                    [](const Token& token) { return token.kind == TokenKind::ConstKeyword; });
                for (const auto* declarator : data->declarators)
                    unit.names.try_emplace(
                        declarator->name.valueText(),
                        Symbol{.kind = is_const ? Symbol::Kind::Other : Symbol::Kind::Outside});
            }
        }
    }

    for (const auto* module : Design::modules_of(tree)) {
        if (module->kind == SyntaxKind::PackageDeclaration || !module->header->name ||
            module->header->name.valueText().empty() ||
            sm.getFullyExpandedLoc(module->header->name.location()).buffer() != buffer)
            continue;
        ModuleReader reader(design, *module, unit, errors, sm, buffer);
        for (const auto* import : imports)
            reader.import_from_unit(*import);
        out.push_back(reader.read());
    }
    return out;
}

} // namespace diagram
