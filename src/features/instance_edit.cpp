#include "instance_edit.hpp"
#include "../port_order.hpp"
#include "../string_utils.hpp"

#include <algorithm>
#include <iterator>

#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>

using namespace slang;
using namespace slang::syntax;
using slang::parsing::Token;

namespace instance_edit {

void append(std::vector<Comment>& to, std::vector<Comment> from) {
    to.insert(to.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end()));
}

/// Reads @p node, whose text must fill @p range up to comments.
static Connection read_connection(const Document& doc, const SyntaxNode* node, ByteRange range) {
    Connection out;
    const auto gap = [&](size_t begin, size_t end) { return syntax_edit::read_gap(doc.slice({begin, end})); };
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
        out.value = syntax_edit::as_expression(doc.slice(name));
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

static Connection read_port_name(const Document& doc, const SyntaxNode* node, ByteRange range) {
    Connection out;
    const auto gap = [&](size_t begin, size_t end) { return syntax_edit::read_gap(doc.slice({begin, end})); };
    if (!node || node->kind == SyntaxKind::EmptyNonAnsiPort) {
        out.after = gap(range.begin, range.end);
        return out;
    }
    const auto name = node->getFirstToken();
    const auto at = doc.typed(name);
    out.kind = Connection::Kind::Ordered;
    out.name = name.valueText();
    out.before = gap(range.begin, at.begin);
    out.after = gap(at.end, range.end);
    return out;
}

/// What stands between @p open and @p shut, each item as @p read reads it.
template <typename Items, typename Read>
static ConnectionList read_list(const Document& doc, const Token& open, const Items& items,
                                const Token& shut, const Read& read) {
    ConnectionList out;
    size_t begin = doc.typed(open).end;
    const SyntaxNode* node = nullptr;
    const auto close = [&](size_t end) {
        auto item = read(doc, node, {begin, end});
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
    for (size_t i = 0; i < items.getChildCount(); ++i) {
        const auto child = items.getChild(i);
        if (child.isNode()) {
            node = child.node();
            continue;
        }
        const auto comma = doc.typed(child.token());
        close(comma.begin);
        begin = comma.end;
        node = nullptr;
    }
    close(doc.typed(shut).begin);
    if (out.items.size() == 1 && out.items[0].kind == Connection::Kind::Blank) {
        append(out.head, std::move(out.items[0].after));
        out.items.clear();
    }
    return out;
}

ConnectionList read_connections(const Document& doc, const HierarchicalInstanceSyntax& inst) {
    return read_list(doc, inst.openParen, inst.connections, inst.closeParen, read_connection);
}

ConnectionList read_port_names(const Document& doc, const PortListSyntax& ports) {
    if (const auto* names = ports.as_if<NonAnsiPortListSyntax>())
        return read_list(doc, names->openParen, names->ports, names->closeParen, read_port_name);
    return read_list(doc, ports.getFirstToken(), SeparatedSyntaxList<MemberSyntax>(nullptr),
                     ports.getLastToken(), read_port_name);
}

bool is_positional(const ConnectionList& list) {
    bool ordered = false;
    bool named = false;
    for (const auto& item : list.items) {
        ordered = ordered || item.kind == Connection::Kind::Ordered;
        named = named || (item.kind != Connection::Kind::Ordered &&
                          item.kind != Connection::Kind::Blank);
    }
    if (ordered && named)
        throw Refusal{"it mixes named and positional connections"};
    return ordered;
}

std::string render(const std::vector<Comment>& head, const std::vector<Item>& items) {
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
    for (size_t i = 0; i < items.size(); ++i) {
        if (!out.ends_with('\n'))
            out += '\n';
        comments(items[i].before);
        out += items[i].value;
        if (i + 1 < items.size())
            out += ',';
        comments(items[i].after);
    }
    if (!out.ends_with('\n'))
        out += '\n';
    return out + ")";
}

// ── The instance ─────────────────────────────────────────────────────────────

static std::vector<Candidate> instances_on_line(const Document& doc, const SyntaxTree& tree,
                                         ByteRange line) {
    std::vector<Candidate> out;
    auto visitor =
        makeSyntaxVisitor([&](auto& self, const HierarchyInstantiationSyntax& node) {
            const auto statement = doc.find(node);
            if (statement && statement->overlaps(line)) {
                const bool alone = node.instances.size() == 1;
                for (const auto* instance : node.instances)
                    if (const auto range = alone ? statement : doc.find(*instance))
                        out.push_back({&node, instance, *range});
            }
            self.visitDefault(node);
        });
    tree.root().visit(visitor);
    return out;
}

/// The instance @p cursor is in, or the only one on its line.
static const Candidate* pick(const std::vector<Candidate>& candidates, size_t cursor, ByteRange line) {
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

std::optional<Selection> instance_at(const Document& doc, const SyntaxTree& tree, int line,
                                     int col) {
    const ByteRange line_range{lsp_position_to_byte_offset(doc.text, line, 0),
                               lsp_position_to_byte_offset(doc.text, line + 1, 0)};
    const auto candidates = instances_on_line(doc, tree, line_range);
    if (candidates.empty())
        return std::nullopt;
    const auto* target =
        pick(candidates, lsp_position_to_byte_offset(doc.text, line, col), line_range);
    const auto& shown = target ? *target : candidates.front();
    return Selection{target ? std::optional(*target) : std::nullopt,
                     std::string(shown.statement->type.valueText())};
}

syntax_edit::Edit replace_connections(const Document& doc, const Candidate& target,
                                      const std::string& list) {
    const size_t begin = doc.typed(target.statement->getFirstToken()).begin;
    const size_t end = doc.typed(target.statement->semi).end;
    // Everything but the list stays as written: attributes, parameters, array
    // dimensions, the statement's other instances.
    auto text = doc.slice({begin, doc.typed(target.instance->openParen).begin}) + list +
                doc.slice({doc.typed(target.instance->closeParen).end, end});
    std::erase(text, '\r');
    return {{begin, end}, std::move(text)};
}

// ── One connection at a time ─────────────────────────────────────────────────

namespace {

/// The positions of a list, null for a blank one, and the commas between them.
struct Positions {
    std::vector<const PortConnectionSyntax*> nodes{nullptr};
    std::vector<Token> commas;

    explicit Positions(const HierarchicalInstanceSyntax& inst) {
        for (size_t i = 0; i < inst.connections.getChildCount(); ++i) {
            const auto child = inst.connections.getChild(i);
            if (child.isToken()) {
                commas.push_back(child.token());
                nodes.push_back(nullptr);
            } else if (child.node() && child.node()->kind != SyntaxKind::EmptyPortConnection) {
                nodes.back() = &child.node()->as<PortConnectionSyntax>();
            }
        }
    }

    /// Up to the last one that is not blank.
    size_t used() const {
        size_t count = nodes.size();
        while (count > 0 && !nodes[count - 1])
            --count;
        return count;
    }

    bool ordered() const {
        return std::ranges::any_of(
            nodes, [](const PortConnectionSyntax* node) {
                return node && node->as_if<OrderedPortConnectionSyntax>();
            });
    }

    const NamedPortConnectionSyntax* named(std::string_view port) const {
        for (const auto* node : nodes)
            if (const auto* named = node ? node->as_if<NamedPortConnectionSyntax>() : nullptr)
                if (named->name.valueText() == port)
                    return named;
        return nullptr;
    }
};

size_t position_of(const std::string& port, std::span<const std::string> ports) {
    if (ports.empty())
        throw Refusal{"its connections are positional, and the order of the module's ports is not "
                      "known"};
    const auto it = std::ranges::find(ports, port);
    if (it == ports.end())
        throw Refusal{"the module has no port '" + port + "'"};
    return static_cast<size_t>(it - ports.begin());
}

} // namespace

std::string connected_to(const Document& doc, const HierarchicalInstanceSyntax& inst,
                         const std::string& port, std::span<const std::string> ports) {
    const Positions positions(inst);
    if (positions.ordered()) {
        const auto at = position_of(port, ports);
        const auto* node = at < positions.nodes.size() ? positions.nodes[at] : nullptr;
        return node ? doc.slice(doc.spelled(*node)) : std::string{};
    }
    const auto* named = positions.named(port);
    if (!named)
        return {};
    if (!named->openParen)
        return doc.slice(doc.typed(named->name));
    return named->expr ? doc.slice(doc.spelled(*named->expr)) : std::string{};
}

std::vector<syntax_edit::Edit> set_connections(const Document& doc,
                                               const HierarchicalInstanceSyntax& inst,
                                               const std::vector<Wanted>& wanted,
                                               std::span<const std::string> ports) {
    std::vector<syntax_edit::Edit> edits;
    const Positions positions(inst);
    // A blank position counts, but not what a stray comma leaves behind names.
    const size_t used = positions.ordered() ? positions.nodes.size() : positions.used();
    syntax_edit::List list{.open = doc.typed(inst.openParen), .close = doc.typed(inst.closeParen)};
    if (used > 0) {
        const auto* last = positions.nodes[used - 1];
        list.last = last ? doc.spelled(*last) : doc.typed(positions.commas.back());
        list.comma = positions.commas.size() >= used;
    }

    std::vector<std::string> added;
    if (positions.ordered()) {
        for (const auto& want : wanted) {
            const auto at = position_of(want.port, ports);
            const auto signal = syntax_edit::as_expression(want.signal);
            if (at >= used) {
                added.resize(std::max(added.size(), at - used + 1));
                added[at - used] = signal;
            } else if (const auto* node = positions.nodes[at]) {
                edits.push_back({doc.spelled(*node), signal});
            } else {
                const auto begin =
                    at == 0 ? list.open.end : doc.typed(positions.commas[at - 1]).end;
                edits.push_back({{begin, begin}, signal});
            }
        }
    } else {
        for (const auto& want : wanted) {
            const auto signal = syntax_edit::as_expression(want.signal);
            const auto* named = positions.named(want.port);
            if (!named) {
                added.push_back("." + syntax_edit::written_name(want.port) + "(" + signal + ")");
            } else if (!named->openParen) {
                const auto end = doc.typed(named->name).end;
                edits.push_back({{end, end}, syntax_edit::as_expression(named->name.rawText())
                                                     .substr(named->name.rawText().size()) +
                                                 "(" + signal + ")"});
            } else if (named->expr) {
                doc.typed(named->closeParen);
                edits.push_back({doc.spelled(*named->expr), signal});
            } else {
                const auto end = doc.typed(named->openParen).end;
                doc.typed(named->closeParen);
                edits.push_back({{end, end}, signal});
            }
        }
    }
    for (auto& edit : syntax_edit::append_to_list(doc, list, added))
        edits.push_back(std::move(edit));
    return edits;
}

} // namespace instance_edit
