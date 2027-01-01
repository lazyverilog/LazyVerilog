#include "module_facts.hpp"

#include "syntax_index_shared.hpp"

#include <slang/parsing/Token.h>
#include <slang/parsing/TokenKind.h>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxVisitor.h>

#include <algorithm>
#include <charconv>
#include <deque>
#include <functional>
#include <map>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

using namespace slang;
using namespace slang::syntax;
using slang::parsing::TokenKind;

namespace {

using Name = std::string_view;

bool is_word(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '$' || c == '\'';
}

/// The statement a `begin .. end` around one statement holds.
const StatementSyntax* only_statement(const StatementSyntax* statement) {
    while (statement) {
        const auto* block = statement->as_if<BlockStatementSyntax>();
        if (!block || block->kind != SyntaxKind::SequentialBlockStatement ||
            block->items.size() != 1)
            return statement;
        const auto* inner = block->items[0]->as_if<StatementSyntax>();
        if (!inner)
            return statement;
        statement = inner;
    }
    return statement;
}

void add_edges(const EventExpressionSyntax& event, Clocking& out) {
    if (const auto* signal = event.as_if<SignalEventExpressionSyntax>()) {
        const auto edge = signal->edge.kind;
        if (edge != TokenKind::PosEdgeKeyword && edge != TokenKind::NegEdgeKeyword &&
            edge != TokenKind::EdgeKeyword)
            return;
        out.edges.push_back({strip_parens(signal->expr), edge != TokenKind::NegEdgeKeyword,
                             edge != TokenKind::PosEdgeKeyword});
        if (signal->iffClause)
            out.conditions.push_back(signal->iffClause->expr);
    } else if (const auto* list = event.as_if<BinaryEventExpressionSyntax>()) {
        add_edges(*list->left, out);
        add_edges(*list->right, out);
    } else if (const auto* paren = event.as_if<ParenthesizedEventExpressionSyntax>()) {
        add_edges(*paren->expr, out);
    }
}

/// What a module declares, with the packed dimensions.
using Signals = std::unordered_map<Name, std::string>;

/// How often each name is read or written under a node.
struct Occurrences {
    std::unordered_map<Name, int> count;

    int of(Name name) const {
        const auto it = count.find(name);
        return it == count.end() ? 0 : it->second;
    }
};

struct OccurrenceReader : SyntaxVisitor<OccurrenceReader> {
    const Signals& signals;
    Occurrences out;

    explicit OccurrenceReader(const Signals& signals) : signals(signals) {}

    void handle(const IdentifierNameSyntax& node) { ++out.count[node.identifier.valueText()]; }
    void handle(const IdentifierSelectNameSyntax& node) {
        ++out.count[node.identifier.valueText()];
        visitDefault(node);
    }
    void handle(const ScopedNameSyntax& node) {
        node.left->visit(*this);
        // `cfg.s1` of a struct is no `s1`; that of a generate block may be.
        if (!signals.contains(root_name(*node.left)))
            node.right->visit(*this);
        else if (const auto* member = node.right->as_if<IdentifierSelectNameSyntax>())
            visitDefault(*member);
    }
    void handle(const BinaryExpressionSyntax& node) { visit_operands(node, *this); }
};

struct Assignment {
    const ExpressionSyntax* left{nullptr};
    /// What the target gets, whole: null where that is worked out from it.
    const ExpressionSyntax* right{nullptr};
    const ExpressionSyntax* added{nullptr}; ///< `b` of `a += b`
    bool updates{false};                    ///< `a += b`, `a++`: `right` is null
    bool counts_up{false};
    int process{-1}; ///< index into ModuleScan::clocked, -1 for combinational
    bool nonblocking{false};
    std::string conditions; ///< the `if`, `case` and loop heads around it
};

/// The assignments of a statement with the conditions they are under.
struct AssignmentReader : SyntaxVisitor<AssignmentReader> {
    std::vector<Assignment>& out;
    int process;
    std::string conditions;

    AssignmentReader(std::vector<Assignment>& out, int process) : out(out), process(process) {}

    void under(const std::string& condition, const SyntaxNode& node) {
        const auto size = conditions.size();
        conditions += condition + ";";
        node.visit(*this);
        conditions.resize(size);
    }
    void handle(const ConditionalStatementSyntax& node) {
        const auto text = compact_text(*node.predicate);
        under(text, *node.statement);
        if (node.elseClause)
            under("!" + text, *node.elseClause->clause);
    }
    void handle(const CaseStatementSyntax& node) {
        const auto text = compact_text(*node.expr);
        for (const auto* item : node.items) {
            std::string label = text + "=default";
            if (const auto* standard = item->as_if<StandardCaseItemSyntax>())
                label = text + "=" + compact_text(*standard->expressions[0]);
            under(label, *item);
        }
    }
    void handle(const ForLoopStatementSyntax& node) { under("for", *node.statement); }
    void handle(const ForeachLoopStatementSyntax& node) { under("foreach", *node.statement); }
    void handle(const BinaryExpressionSyntax& node) { add(node); }
    void handle(const PrefixUnaryExpressionSyntax& node) { add(node); }
    void handle(const PostfixUnaryExpressionSyntax& node) { add(node); }

    void add(const ExpressionSyntax& node) {
        const auto written = written_assignment(node);
        if (!written)
            return;
        const auto* value = strip_parens(written->value);
        out.push_back({.left = strip_parens(written->target),
                       .right = written->updates ? nullptr : value,
                       .added = written->updates ? value : nullptr,
                       .updates = written->updates,
                       .counts_up = written->adds,
                       .process = process,
                       .nonblocking = written->nonblocking,
                       .conditions = conditions});
    }
};

struct ClockedBlock {
    Clocking clocking;
    Name clock;
    Occurrences in_reset; ///< names in the reset branches
};

/// The declarations and assignments of one module, flat.  A name a generate
/// block declares again means two things, so nothing is claimed about it.
struct ModuleScan {
    ScopeNames scopes;
    Signals dimensions; ///< packed; of ports and variables
    std::unordered_set<Name> ports;
    std::unordered_set<Name> arrays;
    std::unordered_set<Name> twice;
    std::unordered_map<Name, Name> alias; ///< `assign a = b;`: a -> b
    std::vector<ClockedBlock> clocked;
    std::vector<Assignment> assignments;
    std::vector<std::pair<Name, const ExpressionSyntax*>> net_values; ///< `wire a = b ^ c;`
    std::vector<PortHandOver> handed_over;
    std::vector<std::vector<Name>> connected; ///< the names each instance is connected to
    int instances{0};
    int other_items{0}; ///< anything but declarations, assigns and edge-triggered blocks

    explicit ModuleScan(const ModuleDeclarationSyntax& module) {
        if (module.header->ports) {
            if (const auto* ansi = module.header->ports->as_if<AnsiPortListSyntax>())
                add_ansi_ports(*ansi);
        }
        for_each_module_item(module.members, [&](const MemberSyntax& member, bool in_generate) {
            add(member, in_generate);
        });
        for (const auto name : twice)
            alias.erase(name);
        std::erase_if(alias, [&](const auto& entry) { return twice.contains(entry.second); });
        for (auto& block : clocked) // `wire ck = clk;` is no second clock
            block.clock = source(block.clock);
    }

    void declare(Name name, std::string dims, bool in_generate) {
        if (name.empty())
            return;
        if (!dimensions.try_emplace(name, std::move(dims)).second && in_generate)
            twice.insert(name);
    }

    static std::string packed(const DataTypeSyntax& type) {
        if (const auto* integer = type.as_if<IntegerTypeSyntax>())
            // `int a` is no single bit.
            return (is_bit_type(type.kind) ? std::string{}
                                           : std::string(integer->keyword.valueText())) +
                   compact_dimensions(integer->dimensions);
        if (const auto* implicit = type.as_if<ImplicitTypeSyntax>())
            return compact_dimensions(implicit->dimensions);
        return compact_text(type);
    }
    void add_ansi_ports(const AnsiPortListSyntax& list) {
        std::string dims;
        for (const auto* item : list.ports) {
            const auto* port = item->as_if<ImplicitAnsiPortSyntax>();
            if (!port)
                continue;
            const DataTypeSyntax* type = nullptr;
            bool directed = false;
            if (const auto* variable = port->header->as_if<VariablePortHeaderSyntax>()) {
                type = variable->dataType;
                directed = bool(variable->direction);
            } else if (const auto* net = port->header->as_if<NetPortHeaderSyntax>()) {
                type = net->dataType;
                directed = bool(net->direction);
            }
            // `input logic [3:0] a, b`: b has the type of a.
            const auto own = type ? packed(*type) : std::string("interface");
            if (directed || !own.empty() || !type || type->kind != SyntaxKind::ImplicitType)
                dims = own;
            const auto name = port->declarator->name.valueText();
            ports.insert(name);
            declare(name, dims, false);
        }
    }

    void add_declarator(const DeclaratorSyntax& declarator, const std::string& dims,
                        bool in_generate) {
        const auto name = declarator.name.valueText();
        declare(name, dims, in_generate);
        if (!declarator.dimensions.empty())
            arrays.insert(name);
    }

    void add(const MemberSyntax& member, bool in_generate) {
        switch (member.kind) {
            case SyntaxKind::PortDeclaration: {
                const auto& declaration = member.as<PortDeclarationSyntax>();
                std::string dims;
                if (const auto* variable = declaration.header->as_if<VariablePortHeaderSyntax>())
                    dims = packed(*variable->dataType);
                else if (const auto* net = declaration.header->as_if<NetPortHeaderSyntax>())
                    dims = packed(*net->dataType);
                for (const auto* declarator : declaration.declarators) {
                    ports.insert(declarator->name.valueText());
                    declare(declarator->name.valueText(), dims, in_generate);
                }
                return;
            }
            case SyntaxKind::DataDeclaration: {
                const auto& declaration = member.as<DataDeclarationSyntax>();
                const auto dims = packed(*declaration.type);
                for (const auto* declarator : declaration.declarators)
                    add_declarator(*declarator, dims, in_generate);
                return;
            }
            case SyntaxKind::NetDeclaration: {
                const auto& declaration = member.as<NetDeclarationSyntax>();
                const auto dims = packed(*declaration.type);
                for (const auto* declarator : declaration.declarators) {
                    add_declarator(*declarator, dims, in_generate);
                    if (declarator->initializer) {
                        const auto* value = strip_parens(declarator->initializer->expr);
                        add_assign(declarator->name.valueText(), value);
                        net_values.emplace_back(declarator->name.valueText(), value);
                    }
                }
                return;
            }
            case SyntaxKind::ContinuousAssign:
                for (const auto* expr : member.as<ContinuousAssignSyntax>().assignments) {
                    const auto* assign = expr->as_if<BinaryExpressionSyntax>();
                    if (!assign)
                        continue;
                    const auto* left = strip_parens(assign->left);
                    const auto* right = strip_parens(assign->right);
                    if (const auto name = plain_identifier(left); !name.empty())
                        add_assign(name, right);
                    assignments.push_back({.left = left, .right = right, .conditions = {}});
                }
                return;
            case SyntaxKind::AlwaysFFBlock:
            case SyntaxKind::AlwaysBlock:
            case SyntaxKind::AlwaysCombBlock:
                add_block(member.as<ProceduralBlockSyntax>());
                return;
            case SyntaxKind::HierarchyInstantiation:
                add_instances(member.as<HierarchyInstantiationSyntax>());
                return;
            case SyntaxKind::ParameterDeclarationStatement:
            case SyntaxKind::TypedefDeclaration:
            case SyntaxKind::GenvarDeclaration:
            case SyntaxKind::PackageImportDeclaration:
            case SyntaxKind::TimeUnitsDeclaration:
            case SyntaxKind::EmptyMember:
                return;
            default:
                ++other_items;
        }
    }

    void add_assign(Name name, const ExpressionSyntax* right) {
        const auto source = plain_identifier(right);
        if (source.empty())
            return;
        // Two assigns to one name: neither is its only source.
        if (!alias.try_emplace(name, source).second)
            twice.insert(name);
    }

    void add_block(const ProceduralBlockSyntax& block) {
        auto clocking =
            read_clocking(block, [&](Name name) { return dimensions.contains(name); }, scopes);
        if (clocking.edges.empty()) {
            if (block.kind == SyntaxKind::AlwaysFFBlock)
                ++other_items;
            AssignmentReader reader(assignments, -1);
            block.statement->visit(reader);
            comb_blocks += 1;
            return;
        }
        const int index = int(clocked.size());
        if (clocking.running) {
            AssignmentReader reader(assignments, index);
            for (const auto* condition : clocking.conditions)
                reader.conditions += compact_text(*condition) + ";";
            clocking.running->visit(reader);
        }
        ClockedBlock entry;
        if (clocking.clock)
            entry.clock = plain_identifier(clocking.clock->expr);
        if (clocking.body) {
            entry.in_reset = occurrences(*clocking.body);
            if (clocking.running) {
                const auto running = occurrences(*clocking.running);
                for (const auto& [name, count] : running.count)
                    entry.in_reset.count[name] -= count;
            }
        }
        entry.clocking = std::move(clocking);
        clocked.push_back(std::move(entry));
    }

    void add_instances(const HierarchyInstantiationSyntax& statement) {
        for (const auto* instance : statement.instances) {
            ++instances;
            auto& names = connected.emplace_back();
            int position = 0;
            for (const auto* connection : instance->connections) {
                const auto used = occurrences(*connection);
                for (const auto& [name, count] : used.count)
                    names.push_back(name);
                if (const auto* named = connection->as_if<NamedPortConnectionSyntax>()) {
                    if (named->openParen)
                        continue;
                    names.push_back(named->name.valueText());
                    handed_over.push_back({std::string(named->name.valueText()),
                                           std::string(statement.type.valueText())});
                } else if (const auto* ordered = connection->as_if<OrderedPortConnectionSyntax>()) {
                    if (const auto name = plain_identifier(connection_expression(ordered->expr));
                        !name.empty())
                        handed_over.push_back({std::string(name),
                                               std::string(statement.type.valueText()), position});
                    ++position;
                } else {
                    ++position; // left open
                }
            }
        }
    }

    Occurrences occurrences(const SyntaxNode& node) const {
        OccurrenceReader reader(dimensions);
        node.visit(reader);
        return std::move(reader.out);
    }
    /// The same of every member of @p module.
    Occurrences occurrences_in(const ModuleDeclarationSyntax& module) const {
        OccurrenceReader reader(dimensions);
        for (const auto* member : module.members)
            member->visit(reader);
        return std::move(reader.out);
    }
    /// What @p assignment is worked out from.
    Occurrences sources(const Assignment& assignment) const {
        OccurrenceReader reader(dimensions);
        for (const auto* expr : {assignment.right, assignment.added,
                                 assignment.updates ? assignment.left : nullptr})
            if (expr)
                expr->visit(reader);
        return std::move(reader.out);
    }

    /// @p name behind the whole-signal assigns that lead to it.
    Name source(Name name) const {
        for (size_t hops = 0; hops <= alias.size(); ++hops) {
            const auto it = alias.find(name);
            if (it == alias.end())
                return name;
            name = it->second;
        }
        return name;
    }
    /// The port @p name is or comes from, or empty.
    Name input_port(Name name) const {
        name = source(name);
        return ports.contains(name) && !twice.contains(name) ? name : Name{};
    }

    int comb_blocks{0};
};

std::optional<long> number(std::string_view text) {
    long value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size())
        return std::nullopt;
    return value;
}

/// `[3:0]` as "3", `[N-1:0]` as "N-1"; empty for any other range.
std::string top_of_range(const std::string& dims) {
    if (!dims.starts_with('[') || !dims.ends_with(":0]") ||
        std::count(dims.begin(), dims.end(), '[') != 1)
        return {};
    return dims.substr(1, dims.size() - 4);
}

/// The number of bits of a range whose top is @p top.
std::string width_of(const std::string& top) {
    if (const auto value = number(top))
        return std::to_string(*value + 1);
    if (top.ends_with("-1") && top.find_first_of("+-*/(?") == top.size() - 2)
        return top.substr(0, top.size() - 2);
    return top + "+1";
}

/// `N-1` -> `N-2`, `3` -> `2`.
std::string one_less(const std::string& top) {
    if (const auto value = number(top))
        return std::to_string(*value - 1);
    if (top.ends_with("-1"))
        return top.substr(0, top.size() - 1) + "2";
    return top + "-1";
}

/// The name and the text in the brackets of `name[...]`, one select only.
std::pair<Name, std::string> selected(const ExpressionSyntax* expr) {
    const auto* name = expr ? expr->as_if<IdentifierSelectNameSyntax>() : nullptr;
    if (!name || name->selectors.size() != 1 || !name->selectors[0]->selector)
        return {};
    return {name->identifier.valueText(), compact_text(*name->selectors[0]->selector)};
}

std::vector<FlopChainFact> flop_chains(const ModuleScan& scan, const Occurrences& all) {
    std::vector<FlopChainFact> out;
    std::unordered_map<Name, int> driven; // assignments outside reset
    for (const auto& assignment : scan.assignments) {
        const auto left = scan.occurrences(*assignment.left);
        for (const auto& [name, count] : left.count)
            driven[name] += count;
    }
    // `assign out = r[N-1];` by `r`: the bit read, and `out`.
    std::unordered_map<Name, std::vector<std::pair<std::string, Name>>> bit_readers;
    for (const auto& assignment : scan.assignments)
        if (assignment.process == -1 && assignment.conditions.empty())
            if (const auto to = plain_identifier(assignment.left); !to.empty())
                if (auto [name, bit] = selected(assignment.right); !name.empty())
                    bit_readers[name].emplace_back(std::move(bit), to);

    // Flops of one clock edge, in however many always blocks.
    struct Edge {
        Name clock;
        Occurrences in_reset;
        std::vector<const Assignment*> assignments;
    };
    std::vector<Edge> edges;
    std::vector<int> edge_of(scan.clocked.size(), -1);
    std::map<std::tuple<Name, bool, bool>, int> known;
    for (size_t i = 0; i < scan.clocked.size(); ++i) {
        const auto& block = scan.clocked[i];
        // A flop that is loaded passes on more than its input.
        if (block.clock.empty() || scan.twice.contains(block.clock) ||
            std::ranges::any_of(block.clocking.resets, &EdgeEvent::loads))
            continue;
        const auto [it, added] = known.try_emplace(
            {block.clock, block.clocking.clock->posedge, block.clocking.clock->negedge},
            int(edges.size()));
        if (added)
            edges.push_back({block.clock, {}, {}});
        edge_of[i] = it->second;
        for (const auto& [name, count] : block.in_reset.count)
            edges[size_t(it->second)].in_reset.count[name] += count;
    }
    // What each clock registers, on either edge.
    std::unordered_map<Name, std::unordered_set<Name>> registered;
    for (const auto& assignment : scan.assignments) {
        if (assignment.process < 0)
            continue;
        registered[scan.clocked[size_t(assignment.process)].clock].insert(
            plain_identifier(assignment.left));
        if (const int edge = edge_of[size_t(assignment.process)]; edge >= 0)
            edges[size_t(edge)].assignments.push_back(&assignment);
    }

    for (const auto& edge : edges) {
        std::vector<std::pair<Name, Name>> steps; // target, source; in order
        const auto usable = [&](Name name) {
            return !name.empty() && !scan.twice.contains(name) && !scan.arrays.contains(name) &&
                   scan.dimensions.contains(name);
        };
        const auto add_step = [&](Name to, Name from) {
            if (usable(to) && usable(from) && to != from && driven[to] == 1 &&
                scan.dimensions.at(to) == scan.dimensions.at(from))
                steps.emplace_back(to, from);
        };
        // Reads of @p name other than by the next flop, and by resets.
        const auto other_uses = [&](Name name, int expected) {
            return all.of(name) - edge.in_reset.of(name) - expected;
        };

        for (const auto* each : edge.assignments) {
            const auto& assignment = *each;
            if (!assignment.nonblocking || !assignment.conditions.empty())
                continue;
            const auto to = plain_identifier(assignment.left);
            if (const auto from = plain_identifier(assignment.right); !from.empty()) {
                add_step(to, from);
                continue;
            }
            const auto* sources =
                assignment.right ? assignment.right->as_if<ConcatenationExpressionSyntax>() : nullptr;
            if (!sources)
                continue;
            if (const auto* targets = assignment.left->as_if<ConcatenationExpressionSyntax>()) {
                if (targets->expressions.size() != sources->expressions.size())
                    continue;
                std::vector<std::pair<Name, Name>> pairs;
                for (size_t i = 0; i < targets->expressions.size(); ++i)
                    pairs.emplace_back(plain_identifier(targets->expressions[i]),
                                       plain_identifier(sources->expressions[i]));
                // One width that differs shifts every pair after it.
                const bool same = std::all_of(pairs.begin(), pairs.end(), [&](const auto& pair) {
                    return usable(pair.first) && usable(pair.second) &&
                           scan.dimensions.at(pair.first) == scan.dimensions.at(pairs[0].first) &&
                           scan.dimensions.at(pair.second) == scan.dimensions.at(pairs[0].first);
                });
                if (same)
                    for (const auto& [target, source] : pairs)
                        add_step(target, source);
                continue;
            }
            // r <= {r[N-2:0], d}, and only r[N-1] is read.
            if (!usable(to) || sources->expressions.size() != 2 || driven[to] != 1)
                continue;
            const auto top = top_of_range(scan.dimensions.at(to));
            const auto from = plain_identifier(sources->expressions[1]);
            const auto [shifted, range] = selected(sources->expressions[0]);
            if (top.empty() || top == "0" || !usable(from) || from == to || shifted != to ||
                !scan.dimensions.at(from).empty())
                continue;
            const auto rest = one_less(top);
            if (range != rest + ":0" && !(rest == "0" && range == "0"))
                continue;
            if (other_uses(to, 2) != 1)
                continue;
            if (const auto readers = bit_readers.find(to); readers != bit_readers.end())
                for (const auto& [bit, reader] : readers->second)
                    if (bit == top)
                        out.push_back({std::string(from), std::string(reader), width_of(top),
                                       std::string(edge.clock), std::string(to)});
        }

        std::unordered_map<Name, Name> next;
        std::unordered_set<Name> flops;
        for (const auto& [to, from] : steps) {
            next.try_emplace(from, to);
            flops.insert(to);
        }
        for (const auto& [first, head] : steps) {
            if (flops.contains(head))
                continue;
            int depth = 1;
            Name last = first;
            for (auto it = next.find(last);
                 it != next.end() && other_uses(last, 2) == 0 && depth <= int(steps.size());
                 it = next.find(last)) {
                last = it->second;
                ++depth;
            }
            // A source this clock already registers is a delay, still flops in
            // a row, but the chain would begin before what is shown.
            if (depth >= 2 && !registered.at(edge.clock).contains(head))
                out.push_back({std::string(head), std::string(last), std::to_string(depth),
                               std::string(edge.clock), std::string(last)});
        }
    }
    return out;
}

/// Finds the pointer that counts up, and under what condition.
class PointerFinder {
public:
    explicit PointerFinder(const ModuleScan& scan) : scan_(scan) {}

    struct Pointer {
        Name name;
        Name clock;
        std::string when;
    };

    /// The register behind the index @p index of a memory, if it is a pointer
    /// that steps by itself when some condition holds.
    std::optional<Pointer> find(const ExpressionSyntax* index) const {
        Name name = base(index);
        if (name.empty())
            return std::nullopt;
        if (!registered(name)) { // assign waddr = wbin[AW-1:0];
            const auto* source = only_comb(name);
            name = source ? base(source) : Name{};
            if (name.empty() || !registered(name))
                return std::nullopt;
        }
        Pointer out{.name = name, .clock = {}, .when = {}};
        for (const auto& assignment : scan_.assignments) {
            if (assignment.process < 0 || plain_identifier(assignment.left) != name)
                continue;
            const auto clock = scan_.clocked[size_t(assignment.process)].clock;
            if (clock.empty() || (!out.clock.empty() && out.clock != clock))
                return std::nullopt;
            out.clock = clock;
            add_step(assignment, name, out.when);
            // wptr_q <= wptr_d, where wptr_d = wptr_q + 1 in always_comb.
            const auto following = plain_identifier(assignment.right);
            if (following.empty() || following == name)
                continue;
            for (const auto& comb : scan_.assignments)
                if (comb.process < 0 && plain_identifier(comb.left) == following)
                    add_step(comb, name, out.when);
        }
        if (out.when.empty())
            return std::nullopt;
        return out;
    }

private:
    static Name base(const ExpressionSyntax* expr) {
        expr = strip_parens(expr);
        if (const auto name = plain_identifier(expr); !name.empty())
            return name;
        const auto* select = expr ? expr->as_if<IdentifierSelectNameSyntax>() : nullptr;
        return select && select->selectors.size() == 1 ? select->identifier.valueText() : Name{};
    }
    bool registered(Name name) const {
        return std::any_of(scan_.assignments.begin(), scan_.assignments.end(), [&](const auto& a) {
            return a.process >= 0 && (a.nonblocking || a.updates) &&
                   plain_identifier(a.left) == name;
        });
    }
    const ExpressionSyntax* only_comb(Name name) const {
        const ExpressionSyntax* found = nullptr;
        for (const auto& assignment : scan_.assignments) {
            if (plain_identifier(assignment.left) != name)
                continue;
            if (found || assignment.process >= 0)
                return nullptr;
            found = assignment.right;
        }
        return found;
    }

    /// What a pointer steps by: nothing for a constant, and for that of `w++`.
    static std::string step_text(const ExpressionSyntax* step) {
        step = strip_parens(step);
        const bool constant = !step || step->kind == SyntaxKind::IntegerLiteralExpression ||
                              step->kind == SyntaxKind::IntegerVectorExpression;
        return constant ? std::string{} : compact_text(*step);
    }

    /// Adds to @p when the condition under which @p assignment is `name + 1`.
    static void add_step(const Assignment& assignment, Name name, std::string& when) {
        struct Finder : SyntaxVisitor<Finder> {
            Name name;
            std::string choice;
            std::optional<std::string> found;
            void handle(const ConditionalExpressionSyntax& node) {
                const auto saved = choice;
                // Written as AssignmentReader writes an `if`, to be compared.
                const auto text = compact_text(*node.predicate) + ";";
                choice = saved + text;
                node.left->visit(*this);
                choice = saved + "!" + text;
                node.right->visit(*this);
                choice = saved;
            }
            void handle(const BinaryExpressionSyntax& node) {
                const auto chain = operator_chain(node);
                // `name + 1` can only be where the chain starts.
                const auto* first = chain.empty() ? nullptr : chain.back();
                if (!first || first->kind != SyntaxKind::AddExpression ||
                    base(first->left) != name) {
                    visit_operands(node, *this);
                    return;
                }
                found = choice + step_text(first->right);
                for (auto it = chain.rbegin() + 1; it != chain.rend(); ++it)
                    (*it)->right->visit(*this);
            }
        } finder;
        finder.name = name;
        if (assignment.right)
            assignment.right->visit(finder);
        else if (assignment.counts_up && plain_identifier(assignment.left) == name)
            finder.found = step_text(assignment.added);
        if (finder.found)
            when += assignment.conditions + *finder.found;
    }

    const ModuleScan& scan_;
};

/// The names @p target writes, whole or in part.
std::vector<Name> target_names(const ExpressionSyntax& target) {
    std::vector<Name> out;
    for_each_target(target, [&](const ExpressionSyntax& place) {
        if (const auto name = root_name(place); !name.empty())
            out.push_back(name);
    });
    return out;
}

/// Whether the module works out how far two pointers are apart: something that
/// comes from one is compared with or subtracted from something that comes from
/// the other, or a register counts up and down.  A memory that is filled and
/// then scanned has two pointers too, but nothing like that.
bool tracks_fill(const ModuleScan& scan, const ModuleDeclarationSyntax& module, Name write,
                 Name read) {
    std::unordered_set<Name> clocks;
    for (const auto& block : scan.clocked)
        for (const auto& edge : block.clocking.edges)
            clocks.insert(plain_identifier(edge.expr));
    std::unordered_map<Name, std::vector<Name>> leads_to;
    for (const auto& assignment : scan.assignments) {
        const auto targets = target_names(*assignment.left);
        const auto used = scan.sources(assignment);
        for (const auto& [name, count] : used.count)
            for (const auto target : targets)
                leads_to[name].push_back(target);
    }
    for (const auto& [target, value] : scan.net_values) {
        const auto used = scan.occurrences(*value);
        for (const auto& [name, count] : used.count)
            leads_to[name].push_back(target);
    }
    // A pointer crosses clocks through a synchronizer's instance.
    std::deque<std::string> instances;
    for (const auto& names : scan.connected) {
        const Name instance = instances.emplace_back("#" + std::to_string(instances.size()));
        for (const auto name : names) {
            if (clocks.contains(name))
                continue;
            leads_to[name].push_back(instance);
            leads_to[instance].push_back(name);
        }
    }
    const auto reached = [&](Name from) {
        std::unordered_set<Name> found{from};
        std::vector<Name> open{from};
        while (!open.empty()) {
            const auto name = open.back();
            open.pop_back();
            if (const auto it = leads_to.find(name); it != leads_to.end())
                for (const auto next : it->second)
                    if (found.insert(next).second)
                        open.push_back(next);
        }
        return found;
    };

    struct Finder : SyntaxVisitor<Finder> {
        const ModuleScan& scan;
        std::unordered_set<Name> from_write, from_read, up, down;
        bool met{false};
        explicit Finder(const ModuleScan& scan) : scan(scan) {}
        static bool any(const Occurrences& names, const std::unordered_set<Name>& set) {
            return std::any_of(names.count.begin(), names.count.end(),
                               [&](const auto& entry) { return set.contains(entry.first); });
        }
        void handle(const BinaryExpressionSyntax& node) {
            const auto chain = operator_chain(node);
            if (!chain.empty()) {
                // The names left of each operator grow along the chain; `up`
                // and `down` take only what is new to them.
                Occurrences left;
                std::vector<Name> to_up, to_down;
                bool writes = false, reads = false;
                const auto add = [&](const ExpressionSyntax& operand) {
                    const auto names = scan.occurrences(operand);
                    for (const auto& [name, count] : names.count) {
                        if (!left.count.try_emplace(name, count).second)
                            continue;
                        to_up.push_back(name);
                        to_down.push_back(name);
                    }
                    writes = writes || any(names, from_write);
                    reads = reads || any(names, from_read);
                };
                add(*chain.back()->left);
                for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
                    const auto kind = (*it)->kind;
                    if (kind == SyntaxKind::AddExpression) {
                        up.insert(to_up.begin(), to_up.end());
                        to_up.clear();
                    } else if (kind == SyntaxKind::SubtractExpression) {
                        down.insert(to_down.begin(), to_down.end());
                        to_down.clear();
                    }
                    if (compares(kind)) {
                        const auto right = scan.occurrences(*(*it)->right);
                        met = met || (writes && any(right, from_read)) ||
                              (reads && any(right, from_write));
                    }
                    add(*(*it)->right);
                }
            }
            count(node);
            visit_operands(node, *this);
        }
        void handle(const PrefixUnaryExpressionSyntax& node) {
            count(node);
            visitDefault(node);
        }
        void handle(const PostfixUnaryExpressionSyntax& node) {
            count(node);
            visitDefault(node);
        }
        /// `n++` and `n -= 1` count as `n + 1` and `n - 1` do.
        void count(const ExpressionSyntax& node) {
            if (const auto written = written_assignment(node); written && written->updates) {
                if (written->adds)
                    up.insert(root_name(*written->target));
                if (written->subtracts)
                    down.insert(root_name(*written->target));
            }
        }
        static bool compares(SyntaxKind kind) {
            switch (kind) {
                case SyntaxKind::SubtractExpression:
                case SyntaxKind::EqualityExpression:
                case SyntaxKind::InequalityExpression:
                case SyntaxKind::CaseEqualityExpression:
                case SyntaxKind::CaseInequalityExpression:
                case SyntaxKind::LessThanExpression:
                case SyntaxKind::LessThanEqualExpression:
                case SyntaxKind::GreaterThanExpression:
                case SyntaxKind::GreaterThanEqualExpression: return true;
                default: return false;
            }
        }
    } finder(scan);
    finder.from_write = reached(write);
    finder.from_read = reached(read);
    for (const auto* member : module.members)
        member->visit(finder);
    if (finder.met)
        return true;
    return std::any_of(scan.assignments.begin(), scan.assignments.end(), [&](const auto& a) {
        const auto name = plain_identifier(a.left);
        return a.process >= 0 && !name.empty() && name != write && name != read &&
               finder.up.contains(name) && finder.down.contains(name);
    });
}

/// Whether a module does little but keep the FIFO of @p memory: nearly all it
/// assigns is the memory, its pointers, what is worked out from them, what
/// they take to step, or the entry that is read.  A UART or a cache with a
/// FIFO in it assigns much more.
bool little_else(const ModuleScan& scan, const std::unordered_set<Name>& memory, Name write,
                 Name read, bool one_clock) {
    struct Uses {
        std::vector<Name> targets;
        std::unordered_set<Name> from;
        const Assignment* assignment; ///< null: the value of a net's declaration
        bool reads_memory{false};
        bool registered() const { return assignment && assignment->process >= 0; }
    };
    const auto words = [](const std::string& text, std::unordered_set<Name>& out) {
        for (size_t at = 0; at < text.size();) {
            size_t end = at;
            while (end < text.size() && is_word(text[end]))
                ++end;
            if (end > at)
                out.insert(Name(text).substr(at, end - at));
            at = std::max(end, at + 1);
        }
    };
    const auto read_from = [&](const Occurrences& used, Uses& uses) {
        for (const auto& [name, count] : used.count) {
            uses.from.insert(name);
            uses.reads_memory = uses.reads_memory || memory.contains(name);
        }
    };
    std::vector<Uses> all;
    for (const auto& assignment : scan.assignments) {
        Uses uses{
            .targets = target_names(*assignment.left), .from = {}, .assignment = &assignment};
        read_from(scan.sources(assignment), uses);
        all.push_back(std::move(uses));
    }
    for (const auto& [target, value] : scan.net_values) {
        Uses uses{.targets = {target}, .from = {}, .assignment = nullptr};
        read_from(scan.occurrences(*value), uses);
        all.push_back(std::move(uses));
    }

    std::unordered_set<Name> own(memory);
    own.insert(write);
    own.insert(read);
    // What is worked out from the pointers, but not from the entries.
    const auto grow = [&](const auto& joins) {
        for (bool more = true; more;) {
            more = false;
            for (const auto& uses : all)
                if (joins(uses))
                    for (const auto target : uses.targets)
                        more = own.insert(target).second || more;
        }
    };
    const auto from_own = [&](const Uses& uses) {
        return !uses.reads_memory && std::any_of(uses.from.begin(), uses.from.end(), [&](Name name) {
            return own.contains(name) && !memory.contains(name);
        });
    };
    grow(from_own);
    if (!one_clock) // a pointer crosses through the instance of a synchronizer
        for (const auto& names : scan.connected)
            if (std::any_of(names.begin(), names.end(), [&](Name name) { return own.contains(name); }))
                own.insert(names.begin(), names.end());
    grow(from_own);
    // The combinational logic that says when to step.
    std::unordered_set<Name> steps;
    for (const auto& uses : all) {
        if (std::none_of(uses.targets.begin(), uses.targets.end(), [&](Name target) {
                return target == write || target == read || memory.contains(target);
            }))
            continue;
        if (uses.assignment)
            words(uses.assignment->conditions, steps);
        if (!uses.targets.empty() && !memory.contains(uses.targets[0]))
            steps.insert(uses.from.begin(), uses.from.end());
    }
    for (const auto& uses : all)
        if (!uses.registered())
            for (const auto target : uses.targets)
                if (steps.contains(target))
                    own.insert(target);
    // The entry, up to the first register behind the memory.
    std::unordered_set<Name> entry;
    for (const auto& uses : all)
        if (uses.reads_memory)
            for (const auto target : uses.targets) {
                own.insert(target);
                if (!uses.registered())
                    entry.insert(target);
            }
    for (const auto& uses : all)
        if (std::any_of(uses.from.begin(), uses.from.end(),
                        [&](Name name) { return entry.contains(name); }))
            own.insert(uses.targets.begin(), uses.targets.end());

    std::unordered_set<Name> mine, others;
    for (const auto& uses : all)
        for (const auto target : uses.targets)
            (own.contains(target) ? mine : others).insert(target);
    size_t other_instances = 0;
    for (const auto& names : scan.connected)
        other_instances += one_clock || std::none_of(names.begin(), names.end(),
                                                     [&](Name name) { return own.contains(name); });
    return other_instances == 0 && others.size() * 4 <= mine.size();
}

ModulePattern read_fifo(const ModuleScan& scan, const ModuleDeclarationSyntax& module) {
    if (scan.arrays.empty() || scan.clocked.empty())
        return ModulePattern::Other;

    // mem_q <= mem_d; and mem_d = mem_q; are one memory.
    std::map<Name, Name> memory;
    for (const auto name : scan.arrays)
        memory[name] = name;
    const auto find = [&](Name name) {
        while (memory[name] != name)
            name = memory[name];
        return name;
    };
    for (const auto& assignment : scan.assignments) {
        const auto left = plain_identifier(assignment.left);
        const auto right = plain_identifier(assignment.right);
        if (memory.contains(left) && memory.contains(right))
            memory[find(left)] = find(right);
    }

    struct Indices {
        std::vector<const ExpressionSyntax*> written;
        std::vector<const ExpressionSyntax*> read;
        bool other{false};
    };
    std::map<Name, Indices> used;
    const auto index_of = [](const IdentifierSelectNameSyntax& name) -> const ExpressionSyntax* {
        const auto* selector = name.selectors.empty() ? nullptr : name.selectors[0]->selector;
        const auto* bit = selector ? selector->as_if<BitSelectSyntax>() : nullptr;
        return bit ? static_cast<const ExpressionSyntax*>(bit->expr) : nullptr;
    };
    struct Reader : SyntaxVisitor<Reader> {
        std::function<void(const IdentifierSelectNameSyntax&)> fn;
        void handle(const BinaryExpressionSyntax& node) { visit_operands(node, *this); }
        void handle(const IdentifierSelectNameSyntax& node) {
            fn(node);
            visitDefault(node);
        }
    } reader;
    reader.fn = [&](const IdentifierSelectNameSyntax& node) {
        const auto name = node.identifier.valueText();
        if (!memory.contains(name))
            return;
        auto& entry = used[find(name)];
        if (const auto* index = index_of(node))
            entry.read.push_back(index);
        else
            entry.other = true;
    };
    for (const auto& assignment : scan.assignments) {
        if (const auto* target = assignment.left->as_if<IdentifierSelectNameSyntax>();
            target && memory.contains(target->identifier.valueText())) {
            auto& entry = used[find(target->identifier.valueText())];
            if (const auto* index = index_of(*target))
                entry.written.push_back(index);
            else
                entry.other = true;
        }
        for (const auto* value : {assignment.right, assignment.added})
            if (value)
                value->visit(reader);
    }

    const PointerFinder pointers(scan);
    const auto only = [&](const std::vector<const ExpressionSyntax*>& indices) {
        std::optional<PointerFinder::Pointer> out;
        for (const auto* index : indices) {
            auto pointer = pointers.find(index);
            if (!pointer || scan.twice.contains(pointer->name) ||
                (out && out->name != pointer->name))
                return std::optional<PointerFinder::Pointer>{};
            out = std::move(pointer);
        }
        return out;
    };
    auto found = ModulePattern::Other;
    for (const auto& [name, indices] : used) {
        if (indices.other || scan.twice.contains(name))
            continue;
        const auto write = only(indices.written);
        const auto read = only(indices.read);
        // The same condition for both is a delay line, not a queue.
        if (write && read && write->name != read->name && write->when != read->when &&
            tracks_fill(scan, module, write->name, read->name)) {
            std::unordered_set<Name> group;
            for (const auto& entry : memory)
                if (find(entry.first) == name)
                    group.insert(entry.first);
            const bool one_clock = write->clock == read->clock;
            if (little_else(scan, group, write->name, read->name, one_clock))
                return one_clock ? ModulePattern::Fifo : ModulePattern::AsyncFifo;
            found = one_clock ? ModulePattern::HasFifo : ModulePattern::HasAsyncFifo;
        }
    }
    return found;
}

} // namespace

std::string compact_text(const SyntaxNode& node) {
    std::string out;
    bool after_base = false; // 8'h ff is three tokens
    for (auto it = node.tokens_begin(); it != node.tokens_end(); ++it) {
        const auto token = *it;
        if (!token || token.isMissing())
            continue;
        const auto text = token.rawText();
        if (text.empty())
            continue;
        const bool joined = std::exchange(after_base, token.kind == TokenKind::IntegerBase) ||
                            text.front() == '\'';
        // An escaped name runs to the next space.
        if (!out.empty() && ((!joined && is_word(out.back()) && is_word(text.front())) ||
                             (out.back() != ' ' && out.find('\\') != std::string::npos)))
            out += ' ';
        for (const char c : text)
            out += static_cast<unsigned char>(c) < 0x20 ? ' ' : c;
    }
    return out;
}

bool is_bit_type(SyntaxKind kind) {
    return kind == SyntaxKind::LogicType || kind == SyntaxKind::RegType ||
           kind == SyntaxKind::BitType;
}

bool is_assignment(SyntaxKind kind) {
    switch (kind) {
        case SyntaxKind::AssignmentExpression:
        case SyntaxKind::NonblockingAssignmentExpression:
        case SyntaxKind::AddAssignmentExpression:
        case SyntaxKind::SubtractAssignmentExpression:
        case SyntaxKind::MultiplyAssignmentExpression:
        case SyntaxKind::DivideAssignmentExpression:
        case SyntaxKind::ModAssignmentExpression:
        case SyntaxKind::AndAssignmentExpression:
        case SyntaxKind::OrAssignmentExpression:
        case SyntaxKind::XorAssignmentExpression:
        case SyntaxKind::LogicalLeftShiftAssignmentExpression:
        case SyntaxKind::LogicalRightShiftAssignmentExpression:
        case SyntaxKind::ArithmeticLeftShiftAssignmentExpression:
        case SyntaxKind::ArithmeticRightShiftAssignmentExpression:
            return true;
        default:
            return false;
    }
}

std::optional<WrittenAssignment> written_assignment(const SyntaxNode& node) {
    if (const auto* binary = node.as_if<BinaryExpressionSyntax>(); binary && is_assignment(node.kind)) {
        const ExpressionSyntax* value = binary->right;
        if (const auto* delayed = value->as_if<TimingControlExpressionSyntax>())
            value = delayed->expr;
        const bool nonblocking = node.kind == SyntaxKind::NonblockingAssignmentExpression;
        return WrittenAssignment{.target = binary->left,
                                 .value = value,
                                 .nonblocking = nonblocking,
                                 .updates = !nonblocking && node.kind != SyntaxKind::AssignmentExpression,
                                 .adds = node.kind == SyntaxKind::AddAssignmentExpression,
                                 .subtracts = node.kind == SyntaxKind::SubtractAssignmentExpression};
    }
    const bool adds = node.kind == SyntaxKind::UnaryPreincrementExpression ||
                      node.kind == SyntaxKind::PostincrementExpression;
    const bool subtracts = node.kind == SyntaxKind::UnaryPredecrementExpression ||
                           node.kind == SyntaxKind::PostdecrementExpression;
    if (!adds && !subtracts)
        return std::nullopt;
    const auto* before = node.as_if<PrefixUnaryExpressionSyntax>();
    return WrittenAssignment{
        .target = before ? before->operand : node.as<PostfixUnaryExpressionSyntax>().operand,
        .value = nullptr,
        .updates = true,
        .adds = adds,
        .subtracts = subtracts};
}

void for_each_target(const ExpressionSyntax& target,
                     const std::function<void(const ExpressionSyntax&)>& write,
                     const std::function<void(const SyntaxNode&)>& read) {
    const auto each = [&](const ExpressionSyntax& part) { for_each_target(part, write, read); };
    if (const auto* paren = target.as_if<ParenthesizedExpressionSyntax>()) {
        each(*paren->expression);
    } else if (const auto* list = target.as_if<ConcatenationExpressionSyntax>()) {
        for (const auto* part : list->expressions)
            each(*part);
    } else if (const auto* stream = target.as_if<StreamingConcatenationExpressionSyntax>()) {
        for (const auto* part : stream->expressions) {
            each(*part->expression);
            if (part->withRange && read)
                read(*part->withRange);
        }
    } else if (const auto* pattern = target.as_if<AssignmentPatternExpressionSyntax>()) {
        if (const auto* items = pattern->pattern->as_if<SimpleAssignmentPatternSyntax>())
            for (const auto* part : items->items)
                each(*part);
        else if (const auto* keyed = pattern->pattern->as_if<StructuredAssignmentPatternSyntax>())
            for (const auto* item : keyed->items)
                each(*item->expr);
    } else {
        write(target);
    }
}

std::string_view root_name(const ExpressionSyntax& place) {
    const auto* at = &place;
    for (;;) {
        if (const auto* name = at->as_if<IdentifierNameSyntax>())
            return name->identifier.valueText();
        if (const auto* select = at->as_if<IdentifierSelectNameSyntax>())
            return select->identifier.valueText();
        if (const auto* element = at->as_if<ElementSelectExpressionSyntax>())
            at = element->left;
        else if (const auto* member = at->as_if<MemberAccessExpressionSyntax>())
            at = member->left;
        else if (const auto* scoped = at->as_if<ScopedNameSyntax>())
            at = scoped->left;
        else
            return {};
    }
}

bool asks_about_type(std::string_view system_function) {
    static constexpr std::string_view names[] = {
        "$bits", "$size",     "$left",      "$right",      "$low",                "$high",
        "$typename", "$increment", "$dimensions", "$unpacked_dimensions", "$isunbounded"};
    return std::ranges::find(names, system_function) != std::end(names);
}

std::vector<const BinaryExpressionSyntax*> operator_chain(const ExpressionSyntax& expr) {
    std::vector<const BinaryExpressionSyntax*> out;
    const auto* node = expr.as_if<BinaryExpressionSyntax>();
    while (node && !is_assignment(node->kind)) {
        out.push_back(node);
        node = node->left->as_if<BinaryExpressionSyntax>();
    }
    return out;
}

std::optional<int64_t> number_value(const ExpressionSyntax& expr) {
    slang::parsing::Token digits;
    if (const auto* sized = expr.as_if<IntegerVectorExpressionSyntax>())
        digits = sized->value;
    else if (expr.kind == SyntaxKind::IntegerLiteralExpression)
        digits = expr.as<LiteralExpressionSyntax>().literal;
    if (digits.kind != TokenKind::IntegerLiteral || digits.isMissing())
        return std::nullopt;
    const auto value = digits.intValue();
    if (value.hasUnknown() || value.getActiveBits() > 31)
        return std::nullopt;
    return int64_t(*value.getRawPtr());
}

namespace {

/// Whether the assignments of a reset branch take anything but constants.
struct LoadReader : SyntaxVisitor<LoadReader> {
    const std::function<bool(Name)>& is_signal;
    std::unordered_set<Name> counters; ///< of `for` loops
    bool reading{false};
    bool found{false};

    explicit LoadReader(const std::function<bool(Name)>& is_signal) : is_signal(is_signal) {}

    void use(Name name) {
        found = found || (reading && !counters.contains(name) && is_signal(name));
    }
    void handle(const IdentifierNameSyntax& node) { use(node.identifier.valueText()); }
    void handle(const IdentifierSelectNameSyntax& node) {
        use(node.identifier.valueText());
        visitDefault(node);
    }
    void handle(const ScopedNameSyntax& node) {
        if (node.separator.kind != TokenKind::DoubleColon) // a member is no name of its own
            node.left->visit(*this);
    }
    void handle(const AssignmentPatternItemSyntax& node) { node.expr->visit(*this); }
    void handle(const InvocationExpressionSyntax& node) {
        const auto name = compact_text(*node.left);
        if (!asks_about_type(name))
            visitDefault(node);
    }
    void handle(const ForLoopStatementSyntax& node) {
        for (const auto* start : node.initializers) {
            if (const auto* assign = start->as_if<BinaryExpressionSyntax>())
                counters.insert(plain_identifier(assign->left));
            else if (const auto* variable = start->as_if<ForVariableDeclarationSyntax>())
                counters.insert(variable->declarator->name.valueText());
        }
        node.statement->visit(*this);
    }
    void handle(const BinaryExpressionSyntax& node) {
        if (!is_assignment(node.kind)) {
            visit_operands(node, *this);
            return;
        }
        const bool before = std::exchange(reading, true);
        node.right->visit(*this);
        reading = before;
    }
};

/// What @p expr says as a number: written as one, `'0`, `'1`, or a parameter
/// that a scope around @p expr gives such a value.
std::optional<int64_t> known_value(const ExpressionSyntax& written, ScopeNames& names,
                                   int depth = 0) {
    const auto* expr = strip_parens(&written);
    if (!expr || depth > 64) // `parameter A = B, B = A`
        return std::nullopt;
    if (const auto value = number_value(*expr))
        return value;
    if (const auto text = compact_text(*expr); text == "'0" || text == "'1")
        return text == "'1";
    const auto name = plain_identifier(expr);
    const auto* found = name.empty() ? nullptr : names.parameter(*expr, name);
    return found && found->initializer ? known_value(*found->initializer->expr, names, depth + 1)
                                       : std::nullopt;
}

enum class Level { Unknown, High, Low };

/// The level of the signal written @p name at which @p expr holds.
Level tested_level(const ExpressionSyntax* expr, const std::string& name, ScopeNames& scopes,
                   int depth = 0) {
    expr = strip_parens(expr);
    if (!expr || depth > 16)
        return Level::Unknown;
    const auto inverted = [](Level level) {
        return level == Level::High ? Level::Low : level == Level::Low ? Level::High : level;
    };
    if (expr->kind == SyntaxKind::UnaryLogicalNotExpression ||
        expr->kind == SyntaxKind::UnaryBitwiseNotExpression)
        return inverted(
            tested_level(expr->as<PrefixUnaryExpressionSyntax>().operand, name, scopes, depth + 1));
    if (const auto* binary = expr->as_if<BinaryExpressionSyntax>()) {
        if (expr->kind == SyntaxKind::LogicalOrExpression ||
            expr->kind == SyntaxKind::BinaryOrExpression ||
            expr->kind == SyntaxKind::LogicalAndExpression ||
            expr->kind == SyntaxKind::BinaryAndExpression) {
            // As long as it is written: down the left side in a loop.
            const ExpressionSyntax* rest = expr;
            for (; rest->kind == expr->kind; rest = rest->as<BinaryExpressionSyntax>().left)
                if (const auto level = tested_level(rest->as<BinaryExpressionSyntax>().right, name,
                                                    scopes, depth + 1);
                    level != Level::Unknown)
                    return level;
            return tested_level(rest, name, scopes, depth + 1);
        }
        const bool equal = expr->kind == SyntaxKind::EqualityExpression ||
                           expr->kind == SyntaxKind::CaseEqualityExpression;
        const bool differs = expr->kind == SyntaxKind::InequalityExpression ||
                             expr->kind == SyntaxKind::CaseInequalityExpression;
        if (!equal && !differs)
            return Level::Unknown;
        const ExpressionSyntax* other = binary->right;
        if (compact_text(*other) == name) // `1'b1 == rst_n`
            other = binary->left;
        else if (compact_text(*binary->left) != name)
            return Level::Unknown;
        const auto value = known_value(*other, scopes);
        const auto level = value == 0   ? Level::Low
                           : value == 1 ? Level::High
                                        : Level::Unknown;
        return differs ? inverted(level) : level;
    }
    return compact_text(*expr) == name ? Level::High : Level::Unknown;
}

} // namespace

const DeclaratorSyntax* ScopeNames::parameter(const SyntaxNode& from, std::string_view name) {
    for (const SyntaxNode* at = from.parent; at; at = at->parent) {
        if (at->kind != SyntaxKind::GenerateBlock && at->kind != SyntaxKind::LoopGenerate &&
            at->kind != SyntaxKind::SequentialBlockStatement &&
            at->kind != SyntaxKind::ParallelBlockStatement && !at->as_if<ModuleDeclarationSyntax>())
            continue;
        const auto [it, added] = declared_.try_emplace(at);
        if (added)
            it->second = names_in(*at);
        if (const auto found = it->second.find(name); found != it->second.end())
            return found->second;
        if (at->as_if<ModuleDeclarationSyntax>())
            break;
    }
    return nullptr;
}

ScopeNames::Names ScopeNames::names_in(const SyntaxNode& scope) {
    Names names;
    const auto parameters = [&](const ParameterDeclarationBaseSyntax& node) {
        if (const auto* values = node.as_if<ParameterDeclarationSyntax>())
            for (const auto* each : values->declarators)
                names.try_emplace(each->name.valueText(), each);
    };
    const auto others = [&](const auto& declarators) {
        for (const auto* each : declarators)
            names.try_emplace(each->name.valueText(), nullptr);
    };
    const auto read = [&](const auto& self, const auto& items) -> void {
        for (const SyntaxNode* item : items) {
            if (const auto* parameter = item->as_if<ParameterDeclarationStatementSyntax>())
                parameters(*parameter->parameter);
            else if (const auto* data = item->as_if<DataDeclarationSyntax>())
                others(data->declarators);
            else if (const auto* net = item->as_if<NetDeclarationSyntax>())
                others(net->declarators);
            else if (const auto* region = item->as_if<GenerateRegionSyntax>())
                self(self, region->members);
        }
    };
    if (const auto* module = scope.as_if<ModuleDeclarationSyntax>()) {
        if (module->header->parameters)
            for (const auto* each : module->header->parameters->declarations)
                parameters(*each);
        read(read, module->members);
    } else if (const auto* block = scope.as_if<GenerateBlockSyntax>()) {
        read(read, block->members);
    } else if (const auto* loop = scope.as_if<LoopGenerateSyntax>()) {
        names.try_emplace(loop->identifier.valueText(), nullptr);
    } else if (const auto* statements = scope.as_if<BlockStatementSyntax>()) {
        read(read, statements->items);
    }
    return names;
}

Clocking read_clocking(const ProceduralBlockSyntax& block,
                       const std::function<bool(std::string_view)>& is_signal,
                       ScopeNames& scopes) {
    Clocking out;
    if (block.kind != SyntaxKind::AlwaysBlock && block.kind != SyntaxKind::AlwaysFFBlock)
        return out;
    const auto* timed = block.statement->as_if<TimingControlStatementSyntax>();
    const auto* control =
        timed ? timed->timingControl->as_if<EventControlWithExpressionSyntax>() : nullptr;
    if (!control)
        return out;
    add_edges(*control->expr, out);
    if (out.edges.empty())
        return out;
    out.body = timed->statement;
    out.running = out.body;
    if (out.edges.size() == 1) {
        out.clock = out.edges[0];
        return out;
    }

    std::vector<std::string> names;
    for (const auto& edge : out.edges)
        names.push_back(compact_text(*edge.expr));
    std::vector<bool> tested(names.size(), false);
    const SyntaxNode* rest = nullptr; // what runs when the last `if` read finds no reset
    const auto tests = [&](const ConditionalStatementSyntax& statement) {
        struct Reader : SyntaxVisitor<Reader> {
            std::unordered_set<std::string> read;
            void handle(const BinaryExpressionSyntax& node) { visit_operands(node, *this); }
            void handle(const NameSyntax& node) { read.insert(compact_text(node)); }
            void handle(const IdentifierNameSyntax& node) { read.insert(compact_text(node)); }
            void handle(const IdentifierSelectNameSyntax& node) {
                read.insert(compact_text(node));
            }
            void handle(const ScopedNameSyntax& node) { read.insert(compact_text(node)); }
        } reader;
        statement.predicate->visit(reader);
        const auto& conditions = statement.predicate->conditions;
        const ExpressionSyntax* condition =
            conditions.size() == 1 ? static_cast<const ExpressionSyntax*>(conditions[0]->expr)
                                   : nullptr;
        const SyntaxNode* otherwise =
            statement.elseClause ? static_cast<const SyntaxNode*>(statement.elseClause->clause)
                                 : nullptr;
        const auto takes_signal = [&](const SyntaxNode& branch) {
            LoadReader loads(is_signal);
            branch.visit(loads);
            return loads.found;
        };
        rest = otherwise;
        bool any = false;
        for (size_t i = 0; i < names.size(); ++i) {
            if (!reader.read.contains(names[i]))
                continue;
            tested[i] = true;
            any = true;
            auto& edge = out.edges[i];
            const auto level = tested_level(condition, names[i], scopes);
            const bool opposite = edge.posedge != edge.negedge && level != Level::Unknown &&
                                  edge.posedge != (level == Level::High);
            const bool first_loads = takes_signal(*statement.statement);
            // `negedge rst_n` with `if (rst_n) q <= d; else q <= 0;`: the reset is the
            // `else`.  Constants before a signal are a reset at the wrong level.
            const bool swapped =
                opposite && otherwise && (first_loads || !takes_signal(*otherwise));
            edge.contradicts = edge.contradicts || (opposite && !swapped);
            edge.loads = edge.loads || (swapped ? takes_signal(*otherwise) : first_loads);
            if (swapped)
                rest = statement.statement;
        }
        if (any)
            out.reset_tests.push_back(statement.predicate);
        return any;
    };

    const auto* first = only_statement(out.body);
    if (const auto* block_statement = first->as_if<BlockStatementSyntax>()) {
        // Several statements: each may have a reset of its own.
        for (const auto* item : block_statement->items)
            if (const auto* conditional = item->as_if<ConditionalStatementSyntax>())
                tests(*conditional);
    } else {
        const SyntaxNode* level = first;
        while (level) {
            const auto* statement = level->as_if<StatementSyntax>();
            const auto* conditional =
                statement ? only_statement(statement)->as_if<ConditionalStatementSyntax>() : nullptr;
            if (!conditional || !tests(*conditional))
                break;
            level = rest;
        }
        out.running = level;
    }

    std::optional<EdgeEvent> clock;
    size_t left = 0;
    for (size_t i = 0; i < names.size(); ++i) {
        if (!tested[i]) {
            clock = out.edges[i];
            ++left;
        }
    }
    if (left != 1) { // which one is the clock is not written here
        out.reset_tests.clear();
        out.running = out.body;
        return out;
    }
    out.clock = clock;
    for (size_t i = 0; i < names.size(); ++i)
        if (tested[i])
            out.resets.push_back(out.edges[i]);
    return out;
}

void for_each_module_item(const SyntaxList<MemberSyntax>& members,
                          const std::function<void(const MemberSyntax&, bool)>& fn) {
    const std::function<void(const SyntaxNode&, bool)> walk = [&](const SyntaxNode& node,
                                                                  bool in_generate) {
        const auto* member = node.as_if<MemberSyntax>();
        if (!member)
            return;
        switch (member->kind) {
            case SyntaxKind::GenerateRegion:
                for (const auto* inner : member->as<GenerateRegionSyntax>().members)
                    walk(*inner, in_generate);
                return;
            case SyntaxKind::GenerateBlock:
                for (const auto* inner : member->as<GenerateBlockSyntax>().members)
                    walk(*inner, true);
                return;
            case SyntaxKind::LoopGenerate:
                walk(*member->as<LoopGenerateSyntax>().block, true);
                return;
            case SyntaxKind::IfGenerate: {
                const auto& conditional = member->as<IfGenerateSyntax>();
                walk(*conditional.block, true);
                if (conditional.elseClause)
                    walk(*conditional.elseClause->clause, true);
                return;
            }
            case SyntaxKind::CaseGenerate:
                for (const auto* item : member->as<CaseGenerateSyntax>().items) {
                    if (const auto* standard = item->as_if<StandardCaseItemSyntax>())
                        walk(*standard->clause, true);
                    else if (const auto* fallback = item->as_if<DefaultCaseItemSyntax>())
                        walk(*fallback->clause, true);
                }
                return;
            case SyntaxKind::ModuleDeclaration:
            case SyntaxKind::InterfaceDeclaration:
            case SyntaxKind::ProgramDeclaration:
                return;
            default:
                fn(*member, in_generate);
        }
    };
    for (const auto* member : members)
        walk(*member, false);
}

std::vector<FlopChainFact> read_flop_chains(const ModuleDeclarationSyntax& module) {
    const ModuleScan scan(module);
    if (scan.clocked.empty())
        return {};
    const auto all = scan.occurrences_in(module);
    return flop_chains(scan, all);
}

ModuleFacts read_module_facts(const ModuleDeclarationSyntax& module) {
    ModuleFacts facts;
    const ModuleScan scan(module);

    for (const auto& hand_over : scan.handed_over)
        if (scan.ports.contains(hand_over.port) && !scan.twice.contains(hand_over.port))
            facts.handed_over.push_back(hand_over);
    std::sort(facts.handed_over.begin(), facts.handed_over.end(), [](const auto& a, const auto& b) {
        return std::tie(a.port, a.module, a.position) < std::tie(b.port, b.module, b.position);
    });
    facts.handed_over.erase(std::unique(facts.handed_over.begin(), facts.handed_over.end()),
                            facts.handed_over.end());

    std::map<Name, uint8_t> roles;
    const auto note = [&](const EdgeEvent& edge, int on_posedge, int on_negedge) {
        const auto* select = edge.expr->as_if<IdentifierSelectNameSyntax>();
        const auto name = select ? select->identifier.valueText() : plain_identifier(edge.expr);
        if (const auto port = scan.input_port(name); !port.empty() && !scan.twice.contains(name))
            roles[port] |= uint8_t((edge.posedge ? on_posedge : 0) | (edge.negedge ? on_negedge : 0));
    };
    const auto reset_role = [](const EdgeEvent& reset, int level) {
        return level | (reset.loads ? kResetLoads : 0) | (reset.contradicts ? kResetContradicts : 0);
    };
    for (const auto& block : scan.clocked) {
        if (block.clocking.clock)
            note(*block.clocking.clock, kClockPosedge, kClockNegedge);
        for (const auto& reset : block.clocking.resets)
            note(reset, reset_role(reset, kResetHigh), reset_role(reset, kResetLow));
    }
    for (const auto& [port, role] : roles)
        facts.edges.push_back({std::string(port), role});

    facts.pattern = read_fifo(scan, module);
    if (facts.pattern != ModulePattern::Other)
        return facts;

    // A module that is nothing but one chain from an input to an output.
    if (scan.clocked.empty() || scan.instances != 0 || scan.other_items != 0 ||
        scan.comb_blocks != 0)
        return facts;
    const auto all = scan.occurrences_in(module);
    const auto chains = flop_chains(scan, all);
    if (chains.size() != 1)
        return facts;
    const auto& chain = chains[0];
    const auto in = scan.input_port(chain.in);
    const auto clock = scan.input_port(chain.clock);
    Name out;
    for (const auto port : scan.ports)
        if (scan.source(port) == scan.source(chain.out) && port != in && port != clock)
            out = out.empty() || port < out ? port : out;
    // Every assign has to belong to the chain: a whole signal, or its last bit.
    const bool only_wires =
        std::all_of(scan.assignments.begin(), scan.assignments.end(), [&](const Assignment& a) {
            return a.process >= 0 || !plain_identifier(a.right).empty() ||
                   plain_identifier(a.left) == Name(chain.out);
        });
    const auto flops = std::count_if(scan.assignments.begin(), scan.assignments.end(),
                                     [](const Assignment& a) { return a.process >= 0; });
    const auto steps = number(chain.depth).value_or(1);
    if (in.empty() || clock.empty() || out.empty() || !only_wires || flops > steps)
        return facts;
    facts.pattern = ModulePattern::FlopChain;
    facts.depth = chain.depth;
    facts.chain_in = in;
    facts.chain_out = out;
    facts.chain_clock = clock;
    return facts;
}
