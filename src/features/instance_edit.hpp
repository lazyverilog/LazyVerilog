#pragma once

#include "../syntax_index.hpp"
#include "syntax_edit.hpp"

#include <span>

/// Reading and changing the connections of an instance in its source: AutoInst
/// in both forms, Connect and Interface.  A module's list of port names is read
/// and written the same way, for AutoArg.
namespace instance_edit {

using syntax_edit::ByteRange;
using syntax_edit::Comment;
using syntax_edit::Document;
using syntax_edit::Refusal;

struct Connection {
    enum class Kind { Blank, Ordered, Named, NamedOpen, Wildcard };
    Kind kind{Kind::Blank};
    std::string name;  // Named and NamedOpen, bare
    std::string value; // Ordered and Named
    std::vector<Comment> before;
    std::vector<Comment> after;
};

/// The connections written in one instance, with the comments that go with each.
struct ConnectionList {
    std::vector<Comment> head; // after the `(`, or all there is in `( )`
    std::vector<Connection> items;
};

/// One item of the list to write.
struct Item {
    std::string value; // empty: nothing connected
    std::vector<Comment> before;
    std::vector<Comment> after;
};

void append(std::vector<Comment>& to, std::vector<Comment> from);

ConnectionList read_connections(const Document& doc,
                                const slang::syntax::HierarchicalInstanceSyntax& inst);

/// The names of a module's `(a, b)`, each with its comments; of `()` only those.
ConnectionList read_port_names(const Document& doc, const slang::syntax::PortListSyntax& ports);

/// Whether every connection of @p list is one of a position.  Refuses a mix.
bool is_positional(const ConnectionList& list);

/// `( ... )` with @p head's comments first and one item per line.
std::string render(const std::vector<Comment>& head, const std::vector<Item>& items);

struct Candidate {
    const slang::syntax::HierarchyInstantiationSyntax* statement;
    const slang::syntax::HierarchicalInstanceSyntax* instance;
    ByteRange range; // of the instance; of the statement when it holds only one
};

/// The instance at a place of the document, and all those of its line.
struct Selection {
    std::optional<Candidate> target; // none when several are on the line and the cursor on neither
    std::string module_name;
};
std::optional<Selection> instance_at(const Document& doc, const slang::syntax::SyntaxTree& tree,
                                     int line, int col);

/// Refuses an instance whose connections cannot be read exactly.
void check_instance(const Document& doc, const slang::syntax::SyntaxTree& tree,
                    const Candidate& target);

/// The whole statement of @p target with @p list as its connections.
syntax_edit::Edit replace_connections(const Document& doc, const Candidate& target,
                                      const std::string& list);

// ── One connection at a time ─────────────────────────────────────────────────

/// Connects @p port to @p signal; to nothing when that is empty.
struct Wanted {
    std::string port;
    std::string signal;
};

/// What is connected to @p port as written, empty for nothing.  @p ports are
/// the module's, in order, for a positional list; empty when not known.
std::string connected_to(const Document& doc, const slang::syntax::HierarchicalInstanceSyntax& inst,
                         const std::string& port, std::span<const std::string> ports);

/// Makes the connections @p wanted, and leaves everything else as written.
std::vector<syntax_edit::Edit>
set_connections(const Document& doc, const slang::syntax::HierarchicalInstanceSyntax& inst,
                const std::vector<Wanted>& wanted, std::span<const std::string> ports);

} // namespace instance_edit
