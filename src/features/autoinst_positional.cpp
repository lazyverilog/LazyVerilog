#include "autoinst_positional.hpp"
#include "../analyzer.hpp"
#include "../port_order.hpp"
#include "../string_utils.hpp"

#include <algorithm>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>

using namespace slang;
using namespace slang::syntax;
using slang::parsing::Token;

namespace {

/// Thrown by the steps below, caught once in autoinst_positional().
struct Refusal {
    std::string reason;
};

struct ByteRange {
    size_t begin{0};
    size_t end{0};
    bool contains(size_t offset) const { return begin <= offset && offset < end; }
    bool overlaps(const ByteRange& other) const { return begin < other.end && other.begin < end; }
};

/// Tokens as byte ranges of the document's own text.
struct Document {
    const SourceManager& sm;
    BufferID buffer;
    std::string_view text;

    /// The text @p token was written as: a macro's whole usage for a token that
    /// comes out of one.
    std::optional<ByteRange> spelled(const Token& token) const {
        SourceRange range(token.location(), token.location() + token.rawText().size());
        while (sm.isMacroLoc(range.start()))
            range = sm.getExpansionRange(range.start());
        if (range.start().buffer() != buffer || range.end().buffer() != buffer)
            return std::nullopt;
        return ByteRange{range.start().offset(), range.end().offset()};
    }

    ByteRange spelled(const SyntaxNode& node) const {
        const auto first = spelled(node.getFirstToken());
        const auto last = spelled(node.getLastToken());
        if (!first || !last)
            throw Refusal{"an include file writes part of the instance"};
        return {first->begin, last->end};
    }

    /// A token that has to be typed right here, not come out of a macro.
    ByteRange typed(const Token& token) const {
        const auto range = spelled(token);
        if (!range || sm.isMacroLoc(token.location()))
            throw Refusal{"a macro or include file writes part of the instance"};
        return *range;
    }

    std::string slice(ByteRange range) const {
        return std::string(text.substr(range.begin, range.end - range.begin));
    }

    /// @p range is @p node's.  An escaped name runs to the next space, so the
    /// `,` or `)` that comes to follow it must not touch it.
    std::string expression(const SyntaxNode& node, ByteRange range) const {
        return slice(range) + (node.getLastToken().rawText().starts_with('\\') ? " " : "");
    }
};

struct Comment {
    std::string text;
    bool own_line{false};  // nothing but space before it on its line
    bool ends_line{false}; // nothing but space after it on its line
};

/// The comments of a stretch between two connections.  Anything else in there
/// (a directive, a macro that expands to nothing) is not a list this can move.
std::vector<Comment> read_gap(std::string_view gap) {
    std::vector<Comment> out;
    bool new_line = false;
    for (size_t i = 0; i < gap.size();) {
        const char c = gap[i];
        if (c == '\n') {
            new_line = true;
            if (!out.empty())
                out.back().ends_line = true;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') {
            ++i;
            continue;
        }
        const auto two = gap.substr(i, 2);
        size_t end = std::string_view::npos;
        if (two == "//")
            end = std::min(gap.find('\n', i), gap.size());
        else if (two == "/*" && (end = gap.find("*/", i + 2)) != std::string_view::npos)
            end += 2;
        if (two == "(*")
            throw Refusal{"a connection has an attribute"};
        if (end == std::string_view::npos)
            throw Refusal{"there is a macro or directive between the connections"};
        auto text = gap.substr(i, end - i);
        while (text.ends_with('\r'))
            text.remove_suffix(1);
        out.push_back({std::string(text), new_line, two == "//"});
        new_line = false;
        i = end;
    }
    return out;
}

struct Connection {
    enum class Kind { Blank, Ordered, Named, NamedOpen, Wildcard };
    Kind kind{Kind::Blank};
    std::string name;  // Named and NamedOpen, bare
    std::string value; // Ordered and Named
    std::vector<Comment> before;
    std::vector<Comment> after;
};

void append(std::vector<Comment>& to, std::vector<Comment> from) {
    to.insert(to.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end()));
}

/// A port's name as the expression that connects the signal of that name.
std::string as_expression(std::string_view name) {
    return std::string(name) + (name.starts_with('\\') ? " " : "");
}

/// The connections written in one instance, with the comments that go with each.
struct ConnectionList {
    std::vector<Comment> head; // after the `(`, or all there is in `( )`
    std::vector<Connection> items;
};

/// Reads @p node, whose text must fill @p range up to comments.
Connection read_connection(const Document& doc, const PortConnectionSyntax* node, ByteRange range) {
    Connection out;
    const auto gap = [&](size_t begin, size_t end) { return read_gap(doc.slice({begin, end})); };
    if (!node || node->kind == SyntaxKind::EmptyPortConnection) {
        out.after = gap(range.begin, range.end);
        return out;
    }

    size_t begin = 0;
    size_t end = 0;
    if (const auto* ordered = node->as_if<OrderedPortConnectionSyntax>()) {
        const auto expr = doc.spelled(*ordered->expr);
        out.kind = Connection::Kind::Ordered;
        out.value = doc.expression(*ordered->expr, expr);
        begin = expr.begin;
        end = expr.end;
    } else if (const auto* named = node->as_if<NamedPortConnectionSyntax>()) {
        const auto name = doc.typed(named->name);
        begin = doc.typed(named->dot).begin;
        end = name.end;
        out.kind = Connection::Kind::Named;
        out.name = named->name.valueText();
        out.value = as_expression(doc.slice(name));
        append(out.after, gap(doc.typed(named->dot).end, name.begin));
        if (named->openParen) {
            const auto open = doc.typed(named->openParen);
            const auto close = doc.typed(named->closeParen);
            append(out.after, gap(end, open.begin));
            end = open.end;
            if (named->expr) {
                const auto expr = doc.spelled(*named->expr);
                out.value = doc.expression(*named->expr, expr);
                append(out.after, gap(end, expr.begin));
                end = expr.end;
            } else {
                out.kind = Connection::Kind::NamedOpen;
                out.value.clear();
            }
            append(out.after, gap(end, close.begin));
            end = close.end;
        }
    } else {
        const auto& wildcard = node->as<WildcardPortConnectionSyntax>();
        out.kind = Connection::Kind::Wildcard;
        begin = doc.typed(wildcard.dot).begin;
        end = doc.typed(wildcard.star).end;
    }
    out.before = gap(range.begin, begin);
    append(out.after, gap(end, range.end));
    return out;
}

ConnectionList read_connections(const Document& doc, const HierarchicalInstanceSyntax& inst) {
    ConnectionList out;
    size_t begin = doc.typed(inst.openParen).end;
    const PortConnectionSyntax* node = nullptr;
    const auto close = [&](size_t end) {
        auto item = read_connection(doc, node, {begin, end});
        // `a, // about a`: the rest of the line a comma ends is about what is
        // before the comma, unless the next connection is on that line too.
        auto& first = item.kind == Connection::Kind::Blank ? item.after : item.before;
        size_t count = 0;
        while (count < first.size() && !first[count].own_line)
            ++count;
        if (count > 0 && first[count - 1].ends_line) {
            auto& previous = out.items.empty() ? out.head : out.items.back().after;
            previous.insert(previous.end(), first.begin(), first.begin() + ptrdiff_t(count));
            first.erase(first.begin(), first.begin() + ptrdiff_t(count));
        }
        out.items.push_back(std::move(item));
    };
    for (size_t i = 0; i < inst.connections.getChildCount(); ++i) {
        const auto child = inst.connections.getChild(i);
        if (child.isNode()) {
            node = &child.node()->as<PortConnectionSyntax>();
            continue;
        }
        const auto comma = doc.typed(child.token());
        close(comma.begin);
        begin = comma.end;
        node = nullptr;
    }
    close(doc.typed(inst.closeParen).begin);
    if (out.items.size() == 1 && out.items[0].kind == Connection::Kind::Blank) {
        append(out.head, std::move(out.items[0].after));
        out.items.clear();
    }
    return out;
}

/// What goes in one position.
struct Position {
    std::string value; // empty: nothing connected
    std::vector<Comment> before;
    std::vector<Comment> after;
};

std::string in_quotes(std::string_view name) { return "'" + std::string(name) + "'"; }

/// Connects a port the instance does not mention to the signal of its name.
Position fill(const PortSlot& slot, size_t index) {
    if (slot.name.empty())
        throw Refusal{"port " + std::to_string(index + 1) + " of the module has no name"};
    return {.value = as_expression(slot.name)};
}

std::vector<Position> place_ordered(std::vector<Connection> items,
                                    const std::vector<PortSlot>& slots) {
    std::vector<Position> out;
    // `(a, b, )` with a port still to come is a list being typed.  With every
    // port written, the blank is the last one, left open on purpose.
    if (!items.empty() && items.back().kind == Connection::Kind::Blank &&
        items.size() != slots.size()) {
        auto tail = std::move(items.back().after);
        items.pop_back();
        append(items.back().after, std::move(tail));
    }
    if (items.size() > slots.size())
        throw Refusal{"it has " + std::to_string(items.size()) + " connections, the module has " +
                      std::to_string(slots.size()) + " ports"};
    for (auto& item : items)
        out.push_back({std::move(item.value), std::move(item.before), std::move(item.after)});
    for (size_t i = out.size(); i < slots.size(); ++i)
        out.push_back(fill(slots[i], i));
    return out;
}

std::vector<Position> place_named(ConnectionList& list, const std::vector<PortSlot>& slots) {
    std::unordered_map<std::string_view, size_t> slot_of;
    for (size_t i = 0; i < slots.size(); ++i)
        if (!slots[i].name.empty())
            slot_of.emplace(bare_port_name(slots[i].name), i);

    std::vector<std::optional<Position>> placed(slots.size());
    bool wildcard = false;
    auto* loose = &list.head; // where a comment of no connection goes
    for (auto& item : list.items) {
        if (item.kind == Connection::Kind::Wildcard || item.kind == Connection::Kind::Blank) {
            wildcard = wildcard || item.kind == Connection::Kind::Wildcard;
            append(*loose, std::move(item.before));
            append(*loose, std::move(item.after));
            continue;
        }
        const auto it = slot_of.find(item.name);
        if (it == slot_of.end())
            throw Refusal{"the module has no port " + in_quotes(item.name)};
        auto& position = placed[it->second];
        if (position)
            throw Refusal{"port " + in_quotes(item.name) + " is connected twice"};
        if (item.kind == Connection::Kind::NamedOpen && slots[it->second].has_default)
            throw Refusal{"'." + item.name +
                          "()' leaves the port open, a blank position would give it its default"};
        position = Position{std::move(item.value), std::move(item.before), std::move(item.after)};
        loose = &position->after;
    }

    std::vector<Position> out;
    for (size_t i = 0; i < slots.size(); ++i) {
        if (wildcard && !placed[i] && slots[i].has_default)
            throw Refusal{"'.*' may leave port " + in_quotes(slots[i].name) + " at its default"};
        out.push_back(placed[i] ? std::move(*placed[i]) : fill(slots[i], i));
    }
    return out;
}

std::string render(const std::vector<Comment>& head, const std::vector<Position>& positions) {
    std::string out = "(";
    const auto comments = [&](const std::vector<Comment>& list) {
        for (const auto& comment : list) {
            if (comment.own_line && !out.ends_with('\n'))
                out += '\n';
            out += (out.ends_with('\n') ? "" : " ") + comment.text;
            out += comment.ends_line ? "\n" : " ";
        }
    };
    comments(head);
    for (size_t i = 0; i < positions.size(); ++i) {
        if (!out.ends_with('\n'))
            out += '\n';
        comments(positions[i].before);
        out += positions[i].value;
        if (i + 1 < positions.size())
            out += ',';
        comments(positions[i].after);
    }
    if (!out.ends_with('\n'))
        out += '\n';
    return out + ")";
}

// ── The module ───────────────────────────────────────────────────────────────

struct Declaration {
    PortOrder order;
    std::string path;
};

std::vector<Declaration> find_declarations(const DocumentState& state, const std::string& module,
                                           std::span<const OpenIndexShard> opened_shards,
                                           const ProjectIndexSnapshot* project_index,
                                           const ProjectOfPath& project_of) {
    std::vector<Declaration> out;
    bool declared = false; // and not only in a branch that was not taken
    const auto add_order = [&](const PortOrder& order, const std::string& path) {
        out.push_back({order, path});
        declared = true;
    };
    const auto add_skipped = [&](const std::string& path) {
        out.push_back({{PortOrderStatus::ConditionalModule, {}}, path});
    };

    const PortOrderReader reader(*state.tree);
    auto visitor = makeSyntaxVisitor([&](auto& self, const ModuleDeclarationSyntax& node) {
        if (node.header->name.valueText() == module)
            add_order(reader.read(node), state.normalized_path);
        self.visitDefault(node);
    });
    state.tree->root().visit(visitor);
    for (const auto& skipped : reader.skipped_modules())
        if (skipped.name == module)
            add_skipped(state.normalized_path);

    const auto add = [&](const SyntaxIndex& index, const std::string& path) {
        for (const auto& entry : index.modules)
            if (entry.name == module)
                add_order(entry.port_order, path);
    };
    // An open buffer answers for its file; the file's shard may be older.
    std::unordered_set<std::string_view> open{state.normalized_path};
    for (const auto& shard : opened_shards) {
        if (!shard.state || !shard.index)
            continue;
        open.insert(shard.state->normalized_path);
        add(*shard.index, shard.state->normalized_path);
        for (const auto& skipped : shard.index->skipped_modules)
            if (skipped.name == module)
                add_skipped(shard.state->normalized_path);
    }
    if (project_index) {
        const auto add_ref = [&](const ProjectIndexModuleRef& ref) {
            const auto& path = project_index->module_path(ref);
            if (ref.shard && !open.contains(path))
                add(*ref.shard, path);
        };
        const auto others = project_index->module_duplicates.find(module);
        if (others != project_index->module_duplicates.end()) {
            for (const auto& ref : others->second)
                add_ref(ref);
        } else if (const auto it = project_index->module_by_name.find(module);
                   it != project_index->module_by_name.end()) {
            add_ref(it->second);
        }
        if (const auto it = project_index->skipped_module_paths.find(module);
            it != project_index->skipped_module_paths.end())
            for (const auto& path : it->second)
                if (!open.contains(path))
                    add_skipped(path);
    }
    if (!declared)
        return {};

    // Another project's module of the same name is another module.  As for
    // references, a file in no project may be meant, and so may every one of
    // them when this project declares none.
    const auto asking = project_of(state.normalized_path);
    if (!asking.empty()) {
        const auto foreign = std::stable_partition(out.begin(), out.end(), [&](const auto& d) {
            const auto project = project_of(d.path);
            return project.empty() || project == asking;
        });
        if (foreign != out.begin())
            out.erase(foreign, out.end());
    }
    return out;
}

std::string file_name(const std::string& path) {
    return std::filesystem::path(path).filename().string();
}

/// The one port list every declaration agrees on.
const std::vector<PortSlot>& agreed_slots(const std::vector<Declaration>& declarations) {
    for (const auto& declaration : declarations) {
        const auto in = " (" + file_name(declaration.path) + ")";
        switch (declaration.order.status) {
            case PortOrderStatus::Known:
                break;
            case PortOrderStatus::ConditionalPorts:
                throw Refusal{"its port list depends on an `ifdef" + in};
            case PortOrderStatus::ConditionalModule:
                throw Refusal{"an `ifdef selects between declarations of it" + in};
            case PortOrderStatus::IncludedPorts:
                throw Refusal{"its port list includes another file" + in};
            case PortOrderStatus::MacroPorts:
                throw Refusal{"a macro writes part of its port list" + in};
            case PortOrderStatus::PragmaPorts:
                throw Refusal{"its port list has a translate_off or translate_on comment" + in};
            case PortOrderStatus::NotListed:
                throw Refusal{"its header does not list every port" + in};
            case PortOrderStatus::Duplicate:
                throw Refusal{"its header lists a port twice" + in};
            default:
                throw Refusal{"its header has a syntax error or an unknown macro" + in};
        }
    }
    const auto& first = declarations.front();
    for (const auto& other : declarations) {
        if (other.order == first.order)
            continue;
        const bool same_name = file_name(first.path) == file_name(other.path);
        throw Refusal{"it is declared with different ports in " +
                      (same_name ? first.path : file_name(first.path)) + " and " +
                      (same_name ? other.path : file_name(other.path))};
    }
    return first.order.slots;
}

// ── The instance ─────────────────────────────────────────────────────────────

struct Candidate {
    const HierarchyInstantiationSyntax* statement;
    const HierarchicalInstanceSyntax* instance;
    ByteRange range; // of the instance; of the statement when it holds only one
};

std::vector<Candidate> instances_on_line(const Document& doc, const SyntaxTree& tree,
                                         ByteRange line) {
    std::vector<Candidate> out;
    const auto range_of = [&](const SyntaxNode& node) -> std::optional<ByteRange> {
        const auto first = node.getFirstToken();
        const auto last = node.getLastToken();
        if (first && last && !first.isMissing() && !last.isMissing()) {
            const auto from = doc.spelled(first);
            const auto to = doc.spelled(last);
            return from && to ? std::optional(ByteRange{from->begin, to->end}) : std::nullopt;
        }
        // Half typed: up to the last token that is there.
        std::optional<ByteRange> range;
        for (auto it = node.tokens_begin(); it != node.tokens_end(); ++it) {
            const Token token = *it;
            if (!token || token.isMissing())
                continue;
            const auto at = doc.spelled(token);
            if (!at)
                return std::nullopt;
            range = range ? ByteRange{range->begin, at->end} : *at;
        }
        return range;
    };
    auto visitor =
        makeSyntaxVisitor([&](auto& self, const HierarchyInstantiationSyntax& node) {
            const auto statement = range_of(node);
            if (statement && statement->overlaps(line)) {
                const bool alone = node.instances.size() == 1;
                for (const auto* instance : node.instances)
                    if (const auto range = alone ? statement : range_of(*instance))
                        out.push_back({&node, instance, *range});
            }
            self.visitDefault(node);
        });
    tree.root().visit(visitor);
    return out;
}

/// The instance @p cursor is in, or the only one on its line.
const Candidate* pick(const std::vector<Candidate>& candidates, size_t cursor, ByteRange line) {
    const Candidate* only = nullptr;
    size_t on_line = 0;
    for (const auto& candidate : candidates) {
        if (candidate.range.contains(cursor))
            return &candidate;
        if (candidate.range.overlaps(line)) {
            only = &candidate;
            ++on_line;
        }
    }
    return on_line == 1 ? only : nullptr;
}

void check_instance(const Document& doc, const SyntaxTree& tree, const Candidate& target) {
    const auto& inst = *target.instance;
    for (const auto& token : {inst.openParen, inst.closeParen, target.statement->semi})
        if (!token || token.isMissing())
            throw Refusal{"the instance is not complete, a '(', ')' or ';' is missing"};

    doc.typed(target.statement->type);
    const auto open = doc.typed(inst.openParen);
    const auto close = doc.typed(inst.closeParen);
    if (module_name_is_conditional(*target.statement, inst.openParen))
        throw Refusal{"an `ifdef selects the module of the instance"};
    if (has_synthesis_pragma(doc.slice({open.begin, close.end})))
        throw Refusal{"there is a translate_off or translate_on comment between the connections"};
    for (auto it = inst.tokens_begin(); it != inst.tokens_end(); ++it) {
        const Token token = *it;
        const auto at = token ? doc.spelled(token) : std::nullopt;
        if (at && at->begin > open.begin && at->begin <= close.begin &&
            follows_conditional_directive(token))
            throw Refusal{"there is an `ifdef between the connections"};
    }

    const size_t begin = doc.typed(target.statement->getFirstToken()).begin;
    const size_t end = doc.typed(target.statement->semi).end;
    for (const auto error : parse_error_locations(tree)) {
        const auto at = offset_in_buffer(doc.sm, error, doc.buffer);
        if (at && begin <= *at && *at < end)
            throw Refusal{"the instance has a syntax error or an unknown macro"};
    }
}

void write_instance(const Document& doc, const Candidate& target,
                    const std::vector<PortSlot>& slots, AutoinstPositional& result) {
    auto list = read_connections(doc, *target.instance);
    bool ordered = false;
    bool named = false;
    for (const auto& item : list.items) {
        ordered = ordered || item.kind == Connection::Kind::Ordered;
        named = named || (item.kind != Connection::Kind::Ordered &&
                          item.kind != Connection::Kind::Blank);
    }
    if (ordered && named)
        throw Refusal{"it mixes named and positional connections"};
    const auto positions =
        named ? place_named(list, slots) : place_ordered(std::move(list.items), slots);

    result.begin = doc.typed(target.statement->getFirstToken()).begin;
    result.end = doc.typed(target.statement->semi).end;
    // Everything but the list stays as written: attributes, parameters, array
    // dimensions, the statement's other instances.
    result.text = doc.slice({result.begin, doc.typed(target.instance->openParen).begin}) +
                  render(list.head, positions) +
                  doc.slice({doc.typed(target.instance->closeParen).end, result.end});
    std::erase(result.text, '\r');
}

} // namespace

std::optional<AutoinstPositional> autoinst_positional(const DocumentState& state, int line, int col,
                                                      std::span<const OpenIndexShard> opened_shards,
                                                      const ProjectIndexSnapshot* project_index,
                                                      const ProjectOfPath& project_of) {
    if (!state.tree || state.tree->getSourceBufferIds().empty())
        return std::nullopt;
    const Document doc{state.tree->sourceManager(), state.tree->getSourceBufferIds().front(),
                       state.text};
    const ByteRange line_range{lsp_position_to_byte_offset(state.text, line, 0),
                               lsp_position_to_byte_offset(state.text, line + 1, 0)};
    const auto candidates = instances_on_line(doc, *state.tree, line_range);
    if (candidates.empty())
        return std::nullopt;

    const auto* target =
        pick(candidates, lsp_position_to_byte_offset(state.text, line, col), line_range);
    const auto& shown = target ? *target : candidates.front();
    AutoinstPositional result;
    result.module_name = shown.statement->type.valueText();

    const auto declarations = find_declarations(state, result.module_name, opened_shards,
                                                project_index, project_of);
    if (declarations.empty())
        return std::nullopt;
    try {
        const auto& slots = agreed_slots(declarations);
        if (slots.empty())
            return std::nullopt;
        if (!target)
            throw Refusal{"there are several instances here, put the cursor on one"};
        check_instance(doc, *state.tree, *target);
        write_instance(doc, *target, slots, result);
    } catch (Refusal& refusal) {
        result.refusal = std::move(refusal.reason);
    }
    return result;
}
