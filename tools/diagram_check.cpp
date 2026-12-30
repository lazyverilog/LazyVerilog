// Checks the wires `:Diagram` draws against slang's elaboration.
//
//   lazyverilog-diagram-check [-f <filelist>] [--quiet] <dir or file>
//   lazyverilog-diagram-check --print [--full] [--width N] [-f <filelist>] <file>
//
// Draws every file of the filelist in full, reads the wires back out of the
// characters (tests/diagram_trace.hpp) and compares them with the elaborated
// design:
//
//   - an elaborated instance is drawn, with each of its connected ports on
//     exactly the nets of the elaborated connection, in the port's direction;
//   - what is drawn at an instance is in the elaboration;
//   - the nets that logic reads and writes are the ones that processes and
//     continuous assignments read and write;
//   - pins on one rail are on one net, and the other way round;
//   - a drawn alias (`a = b`) is a continuous assignment.
//
// Exit code 1 when anything differs.  Generate branches the parameters do not
// select are drawn but not elaborated: only what is extra there is accepted.

#include "analyzer.hpp"
#include "cli_project.hpp"
#include "diagram_trace.hpp"
#include "filelist.hpp"
#include "string_utils.hpp"
#include "thread.hpp"

#include <slang/ast/ASTVisitor.h>
#include <slang/ast/Compilation.h>
#include <slang/ast/TimingControl.h>
#include <slang/ast/expressions/AssignmentExpressions.h>
#include <slang/ast/expressions/CallExpression.h>
#include <slang/ast/expressions/MiscExpressions.h>
#include <slang/ast/expressions/SelectExpressions.h>
#include <slang/ast/symbols/BlockSymbols.h>
#include <slang/ast/symbols/CompilationUnitSymbols.h>
#include <slang/ast/symbols/InstanceSymbols.h>
#include <slang/ast/symbols/MemberSymbols.h>
#include <slang/ast/symbols/PortSymbols.h>
#include <slang/ast/symbols/SubroutineSymbols.h>
#include <slang/ast/symbols/VariableSymbols.h>
#include <slang/parsing/Preprocessor.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceManager.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;
using namespace slang::ast;

namespace {

using Names = std::set<std::string>;

/// Expressions and statements too, and the ones slang could not resolve.
constexpr auto kEverything =
    static_cast<VisitFlags>(int(VisitFlags::AllGood) | int(VisitFlags::Bad));

struct ElabPin {
    Names nets;
    Names elements; ///< of an array of interfaces: `g[0].bus[1]`
    char dir{'?'};
    bool bad{false}; ///< slang could not resolve the connection
};

struct ElabModule {
    std::map<std::string, std::map<std::string, ElabPin>> instances;
    std::map<std::string, std::string> types;
    Names unknown_instances; ///< of modules slang does not have either
    Names reads, writes;
    std::map<char, Names> reads_of; ///< by kind of logic: clocked, comb, other, or `assign a = b;`
    Names nets; ///< every variable and net, ports included
    std::set<std::pair<std::string, std::string>> assigns;
    Names interfaces;
    Names outputs; ///< of the module itself
    Names hierarchical; ///< `u_a.count`: signals of an instance used by name
    bool partial{false}; ///< a generate branch is not elaborated
    bool bad{false};     ///< slang could not resolve some of the logic
};

/// `g_lane[3].u_x` -> `g_lane.u_x`; an unnamed `genblk1` has no name in the
/// source, and none in the diagram.
std::string relative_name(const Symbol& symbol, const InstanceBodySymbol& body) {
    // An element of an instance array has no name; the array has it.
    const Symbol* named = &symbol;
    const Scope* scope = symbol.getParentScope();
    while (scope && scope->asSymbol().kind == SymbolKind::InstanceArray) {
        named = &scope->asSymbol();
        scope = named->getParentScope();
    }
    std::string out(named->name);
    while (scope && &scope->asSymbol() != &body) {
        const auto& parent = scope->asSymbol();
        if (parent.kind == SymbolKind::InstanceBody || parent.kind == SymbolKind::CompilationUnit)
            return {}; // not of this module
        if (parent.kind == SymbolKind::GenerateBlock || parent.kind == SymbolKind::GenerateBlockArray) {
            const auto* block = parent.as_if<GenerateBlockSymbol>();
            const auto* array = parent.as_if<GenerateBlockArraySymbol>();
            const bool unnamed = block ? block->isUnnamed : array->isUnnamed;
            if (!parent.name.empty() && !unnamed)
                out = std::string(parent.name) + "." + out;
        }
        scope = parent.getParentScope();
    }
    return scope ? out : std::string{};
}

/// The same with the index of every array on the way: `g_lane[3].bus[1]`.
std::string indexed_name(const Symbol& symbol, const InstanceBodySymbol& body) {
    std::string out;
    const Symbol* at = &symbol;
    std::string index;
    while (true) {
        const Scope* scope = at->getParentScope();
        if (!scope)
            return {};
        const auto& parent = scope->asSymbol();
        const auto* array = parent.as_if<InstanceArraySymbol>();
        const auto* block = at->as_if<GenerateBlockSymbol>();
        const bool unnamed = block && block->isUnnamed;
        if (array) {
            for (size_t i = 0; i < array->elements.size(); ++i)
                if (array->elements[i] == at)
                    index = "[" + std::to_string(array->range.lower() + int32_t(i)) + "]" + index;
        } else if (parent.kind == SymbolKind::GenerateBlockArray) {
            if (block && block->getArrayIndex())
                index = "[" + block->getArrayIndex()->toString(slang::LiteralBase::Decimal, false) +
                        "]" + index;
        } else {
            const auto* loop = at->as_if<GenerateBlockArraySymbol>();
            if (!at->name.empty() && !unnamed && !(loop && loop->isUnnamed))
                out = std::string(at->name) + index + (out.empty() ? "" : "." + out);
            index.clear();
        }
        if (&parent == &body)
            return out;
        if (parent.kind == SymbolKind::InstanceBody || parent.kind == SymbolKind::CompilationUnit)
            return {};
        at = &parent;
    }
}

/// What @p drawn says about the element of an array is what @p real is: a
/// literal index is that index, and a missing one hides which element it is.
bool same_element(const std::string& drawn, const std::string& real) {
    size_t a = 0, b = 0;
    while (b < real.size()) {
        if (real[b] != '[') {
            if (a >= drawn.size() || drawn[a++] != real[b++])
                return false;
            continue;
        }
        const auto end = real.find(']', b);
        if (a < drawn.size() && drawn[a] == '[') {
            const auto close = drawn.find(']', a);
            if (close == std::string::npos)
                return false;
            const auto index = drawn.substr(a + 1, close - a - 1);
            if (index.find_first_not_of("0123456789") == std::string::npos &&
                index != real.substr(b + 1, end - b - 1))
                return false;
            a = close + 1;
        } else if (real.find('.', end) == std::string::npos) {
            return false; // the array itself; inside its loop a block has no index
        }
        b = end + 1;
    }
    return a == drawn.size() || drawn[a] == '.' || drawn[a] == '*';
}

bool is_net(const Symbol& symbol) {
    return symbol.kind == SymbolKind::Net || symbol.kind == SymbolKind::Variable ||
           symbol.kind == SymbolKind::InterfacePort || symbol.kind == SymbolKind::Port;
}

bool is_static_member(const Symbol& symbol) {
    const auto* scope = symbol.getParentScope();
    if (!scope)
        return false;
    const auto kind = scope->asSymbol().kind;
    return kind == SymbolKind::InstanceBody || kind == SymbolKind::GenerateBlock;
}

/// The nets of @p body that code reads and writes.
struct Uses : ASTVisitor<Uses, kEverything> {
    const InstanceBodySymbol& body;
    Names& reads;
    Names& writes;
    bool writing{false};
    std::set<const Symbol*> called;
    Names* hierarchical{nullptr};
    bool bad{false};

    Uses(const InstanceBodySymbol& body, Names& reads, Names& writes)
        : body(body), reads(reads), writes(writes) {}

    void use(const Symbol& symbol) {
        if (!is_net(symbol) || !is_static_member(symbol))
            return;
        auto name = relative_name(symbol, body);
        if (!name.empty())
            (writing ? writes : reads).insert(std::move(name));
    }
    template <typename T> void as(bool write, const T& node) {
        const bool before = std::exchange(writing, write);
        node.visit(*this);
        writing = before;
    }

    void handle(const NamedValueExpression& node) { use(node.symbol); }
    void handle(const InvalidExpression&) { bad = true; }
    void handle(const InvalidStatement&) { bad = true; }
    void handle(const HierarchicalValueExpression& node) {
        // `bus.valid`: the interface port or instance it goes through.
        for (const auto& element : node.ref.path)
            if (element.symbol->kind == SymbolKind::InterfacePort ||
                element.symbol->kind == SymbolKind::Instance) {
                auto name = relative_name(*element.symbol, body);
                const auto* instance = element.symbol->as_if<InstanceSymbol>();
                if (!name.empty() && instance && !instance->isInterface()) {
                    // The rest of the path, as it is written.
                    bool below = false;
                    for (const auto& part : node.ref.path) {
                        // The blocks of a generate loop have no name of their own.
                        if (below && !part.symbol->name.empty())
                            name += "." + std::string(part.symbol->name);
                        below = below || part.symbol == element.symbol;
                    }
                    if (hierarchical)
                        hierarchical->insert(name);
                }
                if (!name.empty())
                    (writing ? writes : reads).insert(std::move(name));
                return;
            }
        if (node.ref.expr && node.ref.isViaIfacePort())
            return;
        use(node.symbol);
    }
    void handle(const ElementSelectExpression& node) {
        node.value().visit(*this);
        as(false, node.selector());
    }
    void handle(const RangeSelectExpression& node) {
        node.value().visit(*this);
        as(false, node.left());
        as(false, node.right());
    }
    void handle(const AssignmentExpression& node) {
        as(true, node.left());
        if (node.isCompound())
            as(false, node.left());
        as(false, node.right());
    }
    void handle(const LValueReferenceExpression&) {}
    void handle(const UnaryExpression& node) {
        const bool steps = node.op == UnaryOperator::Preincrement ||
                           node.op == UnaryOperator::Postincrement ||
                           node.op == UnaryOperator::Predecrement ||
                           node.op == UnaryOperator::Postdecrement;
        if (steps)
            as(true, node.operand());
        as(false, node.operand());
    }
    void handle(const CallExpression& node) {
        // The type of its argument is all that is used.
        for (const std::string_view query : {"$bits", "$size", "$left", "$right", "$high", "$low",
                                             "$increment", "$dimensions", "$unpacked_dimensions"})
            if (node.getSubroutineName() == query)
                return;
        visitDefault(node);
        if (const auto* target = std::get_if<const SubroutineSymbol*>(&node.subroutine))
            if (called.insert(*target).second)
                as(false, (*target)->getBody());
    }
    void handle(const ImmediateAssertionStatement&) {}
    void handle(const ConcurrentAssertionStatement&) {}
    void handle(const TimedStatement& node) {
        if (node.timing.kind != TimingControlKind::EventList &&
            node.timing.kind != TimingControlKind::ImplicitEvent)
            visit_timing(node.timing);
        else if (node.timing.kind == TimingControlKind::EventList)
            visit_timing(node.timing);
        node.stmt.visit(*this);
    }
    void visit_timing(const TimingControl& timing) {
        if (const auto* list = timing.as_if<EventListControl>()) {
            for (const auto* event : list->events)
                visit_timing(*event);
        } else if (const auto* event = timing.as_if<SignalEventControl>()) {
            if (event->edge != EdgeKind::None)
                as(false, event->expr);
        }
    }
};

/// The nets a port is connected to; the index of `bus[i]` is not one.
void connected_nets(const Expression& expr, const InstanceBodySymbol& body, char dir, ElabPin& pin,
                    Names& hierarchical) {
    Names reads, writes;
    Uses uses(body, reads, writes);
    uses.hierarchical = &hierarchical;
    auto& out = pin.nets;
    if (dir == 'i') {
        expr.visit(uses);
        out.insert(reads.begin(), reads.end());
        pin.bad = pin.bad || uses.bad;
        return;
    }
    uses.writing = true;
    if (const auto* assign = expr.as_if<AssignmentExpression>())
        assign->left().visit(uses);
    else
        expr.visit(uses);
    out.insert(writes.begin(), writes.end());
    pin.bad = pin.bad || uses.bad;
}

struct Collector : ASTVisitor<Collector, kEverything> {
    const InstanceBodySymbol& body;
    ElabModule& out;

    Collector(const InstanceBodySymbol& body, ElabModule& out) : body(body), out(out) {}

    void handle(const InstanceSymbol& instance) {
        // An array counts once, under the name of the array.
        const Symbol* named = &instance;
        std::string name(instance.name);
        const Scope* scope = instance.getParentScope();
        while (scope && scope->asSymbol().kind == SymbolKind::InstanceArray) {
            named = &scope->asSymbol();
            scope = named->getParentScope();
        }
        name = relative_name(*named, body);
        if (name.empty() && !named->name.empty())
            return;
        if (name.empty())
            name = "(no name)";
        out.types[name] = std::string(instance.getDefinition().name);
        if (instance.isInterface())
            out.interfaces.insert(name);
        auto& pins = out.instances[name];
        for (const auto* connection : instance.getPortConnections()) {
            const auto& port = connection->port;
            auto& pin = pins[std::string(port.name)];
            if (port.kind == SymbolKind::InterfacePort) {
                pin.dir = 'b';
                if (const auto* target = connection->getIfaceConn().first) {
                    const Symbol* symbol = target;
                    if (symbol->kind == SymbolKind::Modport)
                        symbol = &symbol->getParentScope()->asSymbol();
                    if (const auto* own = symbol->as_if<InstanceBodySymbol>())
                        symbol = own->parentInstance;
                    // Seen through a port of this module: the port's name.
                    if (const auto* expr = connection->getExpression())
                        connected_nets(*expr, body, 'b', pin, out.hierarchical);
                    if (pin.nets.empty())
                        pin.nets.insert("?iface");
                    // Each of an instance array gets an element of the whole.
                    const bool whole = named != &instance ||
                                       !port.as<InterfacePortSymbol>().getDeclaredRange().value_or(
                                           std::span<const slang::ConstantRange>{}).empty();
                    if (const auto name = indexed_name(*symbol, body); !whole && !name.empty())
                        pin.elements.insert(name);
                }
                continue;
            }
            const auto direction = port.kind == SymbolKind::MultiPort
                                       ? port.as<MultiPortSymbol>().direction
                                       : port.as<PortSymbol>().direction;
            pin.dir = direction == ArgumentDirection::In    ? 'i'
                      : direction == ArgumentDirection::Out ? 'o'
                                                            : 'b';
            const auto* expr = connection->getExpression();
            const bool is_default = expr && port.kind == SymbolKind::Port &&
                                    expr == port.as<PortSymbol>().getInitializer();
            pin.bad = expr && expr->bad();
            if (expr && !is_default)
                connected_nets(*expr, body, pin.dir, pin, out.hierarchical);
        }
    }
    void handle(const UninstantiatedDefSymbol& instance) {
        out.unknown_instances.insert(relative_name(instance, body));
    }
    void handle(const GenerateBlockSymbol& block) {
        if (block.isUninstantiated)
            out.partial = true;
        else
            visitDefault(block);
    }
    void handle(const GenerateBlockArraySymbol& array) {
        if (array.entries.empty())
            out.partial = true;
        visitDefault(array);
    }
    void add_net(const Symbol& symbol) { out.nets.insert(relative_name(symbol, body)); }
    void handle(const NetSymbol& net) {
        add_net(net);
        if (const auto* value = net.getInitializer()) {
            out.writes.insert(relative_name(net, body));
            assign(relative_name(net, body), *value);
        }
    }
    void handle(const VariableSymbol& variable) {
        add_net(variable);
        if (const auto* value = variable.getInitializer()) {
            Names writes, reads;
            Uses uses(body, reads, writes);
            value->visit(uses);
            out.reads.insert(reads.begin(), reads.end());
            if (!reads.empty())
                out.writes.insert(relative_name(variable, body));
        }
    }
    void logic(const auto& node, char kind = 'c') {
        Names reads;
        Uses uses(body, reads, out.writes);
        uses.hierarchical = &out.hierarchical;
        node.visit(uses);
        out.bad = out.bad || uses.bad;
        out.reads.insert(reads.begin(), reads.end());
        out.reads_of[kind].insert(reads.begin(), reads.end());
    }
    void handle(const InterfacePortSymbol& port) { add_net(port); }
    void handle(const PortSymbol& port) {
        if (port.direction == ArgumentDirection::Out)
            out.outputs.insert(std::string(port.name));
    }
    void assign(const std::string& target, const Expression& value) {
        Names writes;
        Uses uses(body, out.reads, writes);
        value.visit(uses);
        const Expression* source = &value;
        while (source->kind == ExpressionKind::Conversion)
            source = &source->as<ConversionExpression>().operand();
        if (const auto* named = source->as_if<NamedValueExpression>())
            out.assigns.emplace(target, relative_name(named->symbol, body));
    }
    void handle(const ContinuousAssignSymbol& symbol) {
        const auto* pair = symbol.getAssignment().as_if<AssignmentExpression>();
        if (!pair) {
            out.bad = true;
            return;
        }
        // `assign a = b;` is no block of logic: one wire with two names.
        const auto* from = &pair->right();
        while (from->kind == ExpressionKind::Conversion)
            from = &from->as<ConversionExpression>().operand();
        const bool alias = pair->left().kind == ExpressionKind::NamedValue &&
                           from->kind == ExpressionKind::NamedValue;
        logic(*pair, alias ? '=' : 'c');
        if (const auto* target = pair->left().as_if<NamedValueExpression>())
            assign(relative_name(target->symbol, body), pair->right());
    }
    void handle(const ProceduralBlockSymbol& block) {
        logic(block.getBody(), kind_of(block));
    }
    static char kind_of(const ProceduralBlockSymbol& block) {
        if (block.procedureKind == ProceduralBlockKind::AlwaysComb)
            return 'c';
        const auto* timed = block.getBody().as_if<TimedStatement>();
        if (!timed || (block.procedureKind != ProceduralBlockKind::Always &&
                       block.procedureKind != ProceduralBlockKind::AlwaysFF))
            return '?';
        if (timed->timing.kind == TimingControlKind::ImplicitEvent)
            return 'c';
        const auto edge = [](const TimingControl& timing) {
            const auto* event = timing.as_if<SignalEventControl>();
            return event && event->edge != EdgeKind::None;
        };
        if (const auto* list = timed->timing.as_if<EventListControl>())
            return std::any_of(list->events.begin(), list->events.end(),
                               [&](const auto* event) { return edge(*event); })
                       ? 'r'
                       : 'c';
        return timed->timing.kind != TimingControlKind::SignalEvent ? '?'
               : edge(timed->timing)                                ? 'r'
                                                                    : 'c';
    }
    void handle(const PrimitiveInstanceSymbol& gate) {
        for (const auto* expr : gate.getPortConnections())
            logic(*expr);
    }
    void handle(const StatementBlockSymbol&) {} // locals of a process
    void handle(const SubroutineSymbol&) {}
    void handle(const ClassType&) {}
    void handle(const GenericClassDefSymbol&) {}
    void handle(const PropertySymbol&) {}
    void handle(const SequenceSymbol&) {}
    void handle(const CovergroupType&) {}
};

struct Bodies : ASTVisitor<Bodies, kEverything> {
    std::map<const DefinitionSymbol*, std::vector<const InstanceBodySymbol*>> found;
    std::set<const InstanceBodySymbol*> seen;
    size_t instances{0};
    void handle(const InstanceSymbol& instance) {
        ++instances;
        const auto* body = &instance.body;
        if (const auto* canonical = instance.getCanonicalBody())
            body = canonical;
        if (!seen.insert(body).second)
            return;
        auto& all = found[&instance.getDefinition()];
        if (all.size() < 6)
            all.push_back(body);
        visitDefault(*body);
    }
};

std::string text(const Names& names) {
    std::string out;
    for (const auto& name : names)
        out += (out.empty() ? "" : ",") + name;
    return "{" + out + "}";
}

class Checker {
public:
    size_t pins{0}, blocks{0}, modules{0}, nets{0}, errors{0}, not_elaborated{0}, skipped{0};
    bool quiet{false};

    void check(const std::string& path, const diagram_trace::Module& drawn,
               const std::vector<ElabModule>& bodies) {
        ++modules;
        const auto fail = [&](const std::string& what) {
            ++errors;
            if (!quiet || errors <= 200)
                std::cout << path << ": " << drawn.name << ": " << what << "\n";
        };
        for (const auto& error : drawn.errors)
            fail("cannot read the picture: " + error);

        Names known;
        for (const auto& body : bodies) {
            known.insert(body.nets.begin(), body.nets.end());
            known.insert(body.hierarchical.begin(), body.hierarchical.end());
        }
        std::map<std::string, std::string> head;
        for (const auto& [a, b] : drawn.same) {
            head[a] = b;
            known.insert(a);
            known.insert(b);
            if (std::none_of(bodies.begin(), bodies.end(), [&, a = a, b = b](const auto& body) {
                    return body.partial || body.assigns.contains({a, b});
                }))
                fail("alias not in the design: " + a + " = " + b);
        }
        const auto root = [&](std::string name) {
            for (auto it = head.find(name); it != head.end(); it = head.find(name))
                name = it->second;
            return name;
        };
        for (const auto& body : bodies)
            known.insert(body.interfaces.begin(), body.interfaces.end());
        const auto drawn_net = [&](const std::string& label) {
            return root(diagram_trace::net_name(label, known));
        };

        for (const auto& wrong : diagram_trace::wrong_ends(drawn, drawn_net))
            fail(wrong);
        Names leaving;
        for (const auto& block : drawn.blocks)
            for (const auto& wire : block.wires)
                for (const auto& name : diagram_trace::split_list(wire.exit))
                    leaving.insert(diagram_trace::net_name(name, known));
        for (const auto& [input, output] : drawn.passes)
            leaving.insert(diagram_trace::net_name(output, known));
        for (const auto& body : bodies)
            for (const auto& output : body.outputs)
                if (!leaving.contains(output) && drawn.notes.find(output) == std::string::npos)
                    fail("output not drawn: " + output);

        // Rails.
        // A name of a branch that is not elaborated: `arb.data` may be a member of
        // `arb`, or a signal of a block; only slang could tell.
        const bool branches = std::any_of(bodies.begin(), bodies.end(),
                                          [](const auto& body) { return body.partial; });
        std::map<int, Names> on_rail;
        std::map<std::string, std::set<int>> rails_of;
        for (const auto& block : drawn.blocks)
            for (const auto& wire : block.wires)
                if (!wire.left && wire.rail >= 0) {
                    const auto net = drawn_net(wire.name);
                    if (branches && !known.contains(net))
                        continue;
                    const auto name = net + element_of(wire.name, bodies);
                    on_rail[wire.rail].insert(name);
                    rails_of[name].insert(wire.rail);
                }
        for (const auto& [rail, names] : on_rail)
            if (names.size() != 1)
                fail("one rail joins " + text(names));
        for (const auto& [name, rails] : rails_of)
            if (rails.size() != 1 && !has_name_in_index(name)) // `bus[i]` of two loops
                fail("several rails for " + name);

        // Instances.
        std::map<std::string, const diagram_trace::Block*> by_name;
        for (const auto& block : drawn.blocks)
            if (!block.logic)
                by_name[block.name.substr(0, block.name.find('['))] = &block;
        for (const auto& body : bodies) {
            for (const auto& name : body.unknown_instances)
                if (!by_name.contains(name))
                    fail("instance not drawn: " + name);
            for (const auto& [name, pins_of] : body.instances) {
                const auto it = by_name.find(name);
                if (it == by_name.end()) {
                    fail("instance not drawn: " + name);
                    continue;
                }
                ++blocks;
                compare(*it->second, name, pins_of, body, drawn.notes, drawn_net, root, fail);
            }
        }
        for (const auto& [name, block] : by_name) {
            const bool elaborated = std::any_of(bodies.begin(), bodies.end(), [&](const auto& body) {
                return body.instances.contains(name) || body.unknown_instances.contains(name);
            });
            if (elaborated)
                continue;
            ++not_elaborated;
            if (std::none_of(bodies.begin(), bodies.end(),
                             [](const auto& body) { return body.partial; }))
                fail("drawn instance is not in the design: " + name);
        }

        // Logic.
        Names reads, writes, drawn_reads, drawn_writes;
        std::map<char, Names> reads_of, drawn_reads_of;
        std::map<std::string, std::set<const diagram_trace::Block*>> drivers;
        bool partial = false;
        for (const auto& body : bodies) {
            partial = partial || body.partial || body.bad;
            skipped += body.bad;
            for (const auto& name : body.reads)
                reads.insert(root(name));
            for (const auto& name : body.writes)
                writes.insert(root(name));
            for (const auto& [kind, names] : body.reads_of)
                for (const auto& name : names)
                    reads_of[kind].insert(root(name));
        }
        for (const auto& block : drawn.blocks) {
            for (const auto& wire : block.wires)
                if (wire.dir != 'i')
                    drivers[drawn_net(wire.name)].insert(&block);
            for (const auto& name : block.internal)
                drivers[root(name)].insert(&block);
        }
        for (const auto& block : drawn.blocks) {
            if (!block.logic)
                continue;
            const char kind = block.name.starts_with("regs")   ? 'r'
                              : block.name.starts_with("comb") ? 'c'
                                                               : '?';
            auto& own_reads = drawn_reads_of[kind];
            for (const auto& wire : block.wires) {
                const auto name = drawn_net(wire.name);
                if (wire.dir != 'o') {
                    drawn_reads.insert(name);
                    own_reads.insert(name);
                } else if (drivers[name].size() == 1) {
                    own_reads.insert(name); // reads back what it alone drives: not drawn
                }
                if (wire.dir != 'i')
                    drawn_writes.insert(name);
            }
            for (const auto& name : block.internal) {
                drawn_writes.insert(root(name));
                own_reads.insert(root(name));
            }
            const auto open = block.head.find("@(");
            if (open != std::string::npos) {
                std::istringstream words(block.head.substr(open + 2));
                for (std::string word; words >> word;) {
                    if (word == "posedge" || word == "negedge" || word == "edge")
                        continue;
                    while (word.starts_with('!') || word.starts_with('~'))
                        word.erase(0, 1);
                    const auto name = drawn_net(word.substr(0, word.find_first_of(",)")));
                    drawn_reads.insert(name);
                    own_reads.insert(name);
                    // As written in its generate block; the row on top has it whole.
                    for (const auto& read : reads_of['r'])
                        if (read.ends_with("." + word.substr(0, word.find_first_of(",)"))))
                            own_reads.insert(read);
                    if (word.find(')') != std::string::npos)
                        break;
                }
            }
        }
        for (const auto& name : writes) {
            ++nets;
            if (!drawn_writes.contains(name) && !is_alias_target(name, drawn))
                fail("logic writes " + name + ", not drawn");
        }
        for (const auto& name : drawn_writes)
            if (!writes.contains(name) && !partial)
                fail("drawn as written by logic, is not: " + name);
        for (const auto& name : reads) {
            ++nets;
            const auto drawn_by = [&](char kind) {
                return !reads_of[kind].contains(name) || drawn_reads_of[kind].contains(name);
            };
            if (!drawn_reads.contains(name) && !drawn_writes.contains(name) &&
                !is_alias_source(name, drawn))
                fail("logic reads " + name + ", not drawn");
            else if (!drawn_by('r'))
                fail("registers read " + name + ", not drawn");
            else if (!drawn_by('c'))
                fail("combinational logic reads " + name + ", not drawn");
        }
        for (const auto& name : drawn_reads)
            if (!reads.contains(name) && !partial)
                fail("drawn as read by logic, is not: " + name);
    }

    void fail_overview(const std::string& path, int width, const std::string& what) {
        ++errors;
        std::cout << path << " at " << width << ": " << what << "\n";
    }

private:
    /// The indices in @p label when it names an interface or something in an
    /// instance: those are apart, while the bits of a signal share its rail.
    static std::string element_of(const std::string& label, const std::vector<ElabModule>& bodies) {
        const auto plain = diagram_trace::without_selects(label);
        std::string best;
        for (const auto& body : bodies)
            for (const auto* names : {&body.interfaces, &body.hierarchical})
                for (const auto& name : *names)
                    if (name.size() > best.size() && plain.starts_with(name) &&
                        (plain.size() == name.size() || plain[name.size()] == '.' ||
                         plain[name.size()] == '*'))
                        best = name;
        if (best.empty())
            return {};
        std::string out;
        size_t seen = 0;
        for (size_t at = 0; at < label.size(); ++at) {
            if (label[at] == '[') {
                const auto end = std::min(label.find(']', at), label.size() - 1);
                out += "#" + std::to_string(seen) + label.substr(at, end - at + 1);
                at = end;
            } else if (++seen > best.size()) {
                break;
            }
        }
        return out;
    }
    /// The pin `[0].n`, or `g[0].u.n` of the block `g.u`, is `.n` of an
    /// element; `[0]` is the element itself, and empty here.
    static std::string own_part(const std::string& pin, const std::string& block) {
        if (pin.find('[') == std::string::npos)
            return pin;
        const auto plain = diagram_trace::without_selects(pin);
        return plain.starts_with(block) ? plain.substr(block.size()) : plain;
    }
    static bool has_name_in_index(const std::string& name) {
        for (auto at = name.find('['); at != std::string::npos; at = name.find('[', at + 1))
            if (name.substr(at + 1, name.find(']', at) - at - 1).find_first_not_of("0123456789:") !=
                std::string::npos)
                return true;
        return false;
    }
    static bool is_alias_target(const std::string& name, const diagram_trace::Module& drawn) {
        return std::any_of(drawn.same.begin(), drawn.same.end(),
                           [&](const auto& pair) { return pair.first == name; }) ||
               is_alias_source(name, drawn);
    }
    static bool is_alias_source(const std::string& name, const diagram_trace::Module& drawn) {
        return std::any_of(drawn.same.begin(), drawn.same.end(),
                           [&](const auto& pair) { return pair.second == name; });
    }

    template <typename Net, typename Root, typename Fail>
    void compare(const diagram_trace::Block& block, const std::string& name,
                 const std::map<std::string, ElabPin>& expected, const ElabModule& body,
                 const std::string& notes, Net&& drawn_net, Root&& root, Fail&& fail) {
        std::map<std::string, ElabPin> drawn;
        std::map<std::string, std::set<char>> dirs;
        for (const auto& wire : block.wires) {
            const auto want = expected.find(wire.pin);
            if (want != expected.end() && !want->second.bad)
                for (const auto& element : want->second.elements)
                    if (!same_element(wire.name, element))
                        fail(block.name + "." + wire.pin + ": drawn " + wire.name + ", is " + element);
            drawn[wire.pin].nets.insert(drawn_net(wire.name));
            dirs[wire.pin].insert(wire.dir);
        }
        for (const auto& [pin, net] : block.clocks) {
            drawn[pin].nets.insert(drawn_net(net));
            dirs[pin].insert('i');
        }
        for (const auto& [pin, want] : expected) {
            if (want.bad) {
                ++skipped;
                continue;
            }
            ++pins;
            Names nets_wanted;
            for (const auto& name : want.nets)
                nets_wanted.insert(root(name));
            const auto it = drawn.find(pin);
            const Names have = it == drawn.end() ? Names{} : it->second.nets;
            if (nets_wanted.contains("?iface")) {
                if (have.empty())
                    fail(block.name + "." + pin + ": interface not drawn");
                continue;
            }
            if (have != nets_wanted)
                fail(block.name + "." + pin + ": drawn " + text(have) + ", is " +
                     text(nets_wanted));
            else if (!have.empty() && block.resolved && dirs[pin] != std::set<char>{want.dir})
                fail(block.name + "." + pin + ": direction drawn " +
                     std::string(dirs[pin].begin(), dirs[pin].end()) + ", is " + want.dir);
        }
        for (const auto& [written, have] : drawn)
            if (const auto pin = own_part(written, name);
                !expected.contains(pin) && !pin.empty() && !(pin.starts_with('.') && body.hierarchical.contains(name + pin)) &&
                // One that slang could not follow either is counted, not compared.
                !(pin.starts_with('.') && (body.bad || !body.unknown_instances.empty()) && ++skipped) &&
                pin != "(all)" && notes.find(" has no port " + pin) == std::string::npos &&
                // A signal used by name in a branch that is not elaborated.
                !(body.partial && (pin.starts_with('.') || dirs[written] == std::set<char>{'o'})))
                fail(block.name + "." + pin + ": no such port");
    }
};

int usage() {
    std::cerr << "Usage: lazyverilog-diagram-check [-f <filelist>] [--quiet] <dir or file>\n"
                 "       lazyverilog-diagram-check --print [--full] [--width N] [-f <filelist>] "
                 "<file>\n";
    return 2;
}

} // namespace

static int run(int argc, char* argv[]) {
    std::string filelist, target;
    diagram::RenderOptions options;
    bool print = false;
    Checker checker;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-f" && i + 1 < argc)
            filelist = argv[++i];
        else if (arg == "--width" && i + 1 < argc)
            options.width = std::atoi(argv[++i]);
        else if (arg == "--full")
            options.full = true;
        else if (arg == "--print")
            print = true;
        else if (arg == "--quiet")
            checker.quiet = true;
        else if (arg.starts_with("-") || !target.empty())
            return usage();
        else
            target = arg;
    }
    if (target.empty())
        return usage();

    const auto project = resolve_cli_project(fs::absolute(target), filelist);
    const auto vcode = load_vcode(project.root, project.config);
    Analyzer analyzer;
    analyzer.set_project_index_publish_debounce_ms(0);
    analyzer.set_project_config(project.config.design.define, vcode.include_dirs, vcode.files,
                                nullptr, vcode.file_sizes);
    analyzer.wait_for_background_index_idle();

    const auto picture_of = [&](const std::string& path, const diagram::RenderOptions& how) {
        const auto uri = uri_from_path(path);
        analyzer.open(uri, read_file_text_optional(path).value_or(""));
        const auto state = analyzer.get_state(uri);
        const auto start = std::chrono::steady_clock::now();
        const auto modules = diagram::read_modules(analyzer, *state);
        const auto read = std::chrono::steady_clock::now();
        auto picture = diagram::render(modules, how);
        if (print) {
            const auto ms = [](auto time) {
                return std::chrono::duration_cast<std::chrono::milliseconds>(time).count();
            };
            std::cerr << "read " << ms(read - start) << " ms, drawn in "
                      << ms(std::chrono::steady_clock::now() - read) << " ms\n";
        }
        analyzer.close(uri);
        return picture;
    };
    if (print) {
        for (const auto& line : picture_of(fs::absolute(target).string(), options).lines)
            std::cout << line << "\n";
        return 0;
    }

    slang::SourceManager sm;
    for (const auto& dir : vcode.include_dirs)
        (void)sm.addUserDirectories(dir);
    slang::Bag bag;
    slang::parsing::PreprocessorOptions preprocessor;
    preprocessor.predefines = project.config.design.define;
    bag.set(preprocessor);
    CompilationOptions compile_options;
    compile_options.flags |= CompilationFlags::AllowTopLevelIfacePorts;
    bag.set(compile_options);
    Compilation compilation(bag);
    for (const auto& path : vcode.files)
        if (auto tree = slang::syntax::SyntaxTree::fromFile(path, sm, bag))
            compilation.addSyntaxTree(*tree);
    Bodies bodies;
    compilation.getRoot().visit(bodies);

    std::map<std::pair<std::string, std::string>, std::vector<ElabModule>> design;
    for (const auto& [definition, all] : bodies.found) {
        const auto path = normalize_filesystem_path(
            sm.getFullPath(definition->location.buffer())).string();
        auto& out = design[{path, std::string(definition->name)}];
        for (const auto* body : all) {
            Collector collector(*body, out.emplace_back());
            body->visit(collector);
        }
    }

    size_t unused = 0;
    for (const auto& path : vcode.files) {
        // The overviews: nothing over a wire or a text, and inside the window.
        for (const int width : {80, 100, 120, 200}) {
            const auto overview = picture_of(path, {.width = width});
            for (const auto& line : overview.lines)
                if (line.size() > size_t(width))
                    checker.fail_overview(path, width, "too wide: " + line);
            for (size_t i = 0; i < overview.modules.size(); ++i)
                for (const auto& error : diagram_trace::trace(overview, i).errors)
                    checker.fail_overview(path, width, error);
        }
        const auto picture = picture_of(path, {.width = 120, .full = true});
        for (size_t i = 0; i < picture.modules.size(); ++i) {
            const auto it = design.find({normalize_filesystem_path(path).string(), picture.modules[i].name});
            if (it == design.end()) {
                ++unused;
                continue;
            }
            checker.check(fs::path(path).filename().string(), diagram_trace::trace(picture, i),
                          it->second);
        }
    }
    std::cout << checker.modules << " modules, " << checker.blocks << " instances, "
              << checker.pins << " ports, " << checker.nets << " nets of logic compared; "
              << checker.not_elaborated << " drawn instances not elaborated, " << unused
              << " modules not in the elaborated design, " << checker.skipped
              << " connections or bodies slang could not resolve; " << checker.errors << " differences\n";
    return checker.errors || checker.modules == 0 ? 1 : 0;
}

int main(int argc, char** argv) {
    return run_on_thread([&] { return run(argc, argv); });
}
