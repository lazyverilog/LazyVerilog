#pragma once

#include "../document_state.hpp"

#include <slang/syntax/SyntaxFwd.h>
#include <slang/text/SourceLocation.h>

#include <exception>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct FormatOptions;

namespace slang {
class SourceManager;
namespace parsing {
class Token;
}
}

/// Edits of a document made from its syntax tree.  What a feature replaces is
/// the range of a node or token, never the outcome of a search in the text,
/// where a `)` or `;` may be part of a comment, an expression or another
/// statement of the line.
namespace syntax_edit {

/// Why something cannot be edited.  Thrown by whatever finds out, caught by the
/// feature, which shows it: an edit is right or it is refused.
struct Refusal : std::exception {
    explicit Refusal(std::string why) : reason(std::move(why)) {}
    const char* what() const noexcept override { return reason.c_str(); }
    std::string reason;
};

struct ByteRange {
    size_t begin{0};
    size_t end{0};
    bool contains(size_t offset) const { return begin <= offset && offset < end; }
    bool overlaps(const ByteRange& other) const { return begin < other.end && other.begin < end; }
};

/// @p text in place of @p range; an insertion when that is empty.
struct Edit {
    ByteRange range;
    std::string text;
};

/// Tokens as byte ranges of the document's own text.
struct Document {
    const slang::SourceManager& sm;
    slang::BufferID buffer;
    std::string_view text;

    /// Of a state that has a tree with a buffer, else nullopt.
    static std::optional<Document> of(const DocumentState& state);

    /// The text @p token was written as: a macro's whole usage for a token that
    /// comes out of one.  Nullopt for one of an include file.
    std::optional<ByteRange> spelled(const slang::parsing::Token& token) const;
    std::optional<ByteRange> find(const slang::syntax::SyntaxNode& node) const;

    /// The same, refusing where there is none.
    ByteRange spelled(const slang::syntax::SyntaxNode& node) const;
    /// A token that has to be typed right here, not come out of a macro.
    ByteRange typed(const slang::parsing::Token& token) const;

    std::string slice(ByteRange range) const;

    /// @p range is @p node's.  An escaped name runs to the next space, so the
    /// `,` or `)` that comes to follow it must not touch it.
    std::string expression(const slang::syntax::SyntaxNode& node, ByteRange range) const;

    /// The space the line of @p offset starts with.
    std::string indent_at(size_t offset) const;
    /// Whether only space comes before @p offset on its line.
    bool starts_line(size_t offset) const;

    /// 0-based line and LSP column.
    std::pair<int, int> position(size_t offset) const;
};

struct Comment {
    std::string text;
    bool own_line{false};  // nothing but space before it on its line
    bool ends_line{false}; // nothing but space after it on its line
};

/// The comments of a stretch between two items of a list.  Refuses anything
/// else in there: a directive, or a macro that expands to nothing.
std::vector<Comment> read_gap(std::string_view gap);

/// A comma-separated list in parentheses.
struct List {
    ByteRange open;                ///< the `(`
    ByteRange close;               ///< the `)`
    std::optional<ByteRange> last; ///< its last item, if it has any
    bool comma{false};             ///< whether a comma follows that
};

/// Adds @p items to the end of @p list, laid out as the items there are.
std::vector<Edit> append_to_list(const Document& doc, const List& list,
                                 const std::vector<std::string>& items);

/// Adds @p lines, each with @p indent, below the code that ends at @p offset.
Edit insert_lines_after(const Document& doc, size_t offset, const std::vector<std::string>& lines,
                        const std::string& indent);

/// @p edit of @p text with what it writes formatted, at the indent of its line.
Edit formatted(std::string_view text, Edit edit, const FormatOptions& format);

/// @p edits, which do not overlap, applied to @p text.
std::string apply(std::string_view text, std::vector<Edit> edits);

/// @p name as code writes it: with `\` and a space where it needs them.
std::string written_name(std::string_view name);

/// A port's or signal's name, taken from code, as an expression.
std::string as_expression(std::string_view name);

// ── Declarations of a module ─────────────────────────────────────────────────

/// The innermost module on @p line, the first one of the file when that is negative;
/// of several there the one @p col is in, if it is given.
const slang::syntax::ModuleDeclarationSyntax*
module_at(const Document& doc, const slang::syntax::SyntaxNode& root, int line, int col = -1);

/// Every name @p module declares, its ports and parameters included, at any
/// depth but in no nested module.
std::set<std::string> declared_names(const slang::syntax::ModuleDeclarationSyntax& module);

/// How often @p node refers to @p names: in expressions, and as `.name`.
size_t count_uses(const slang::syntax::SyntaxNode& node, const std::set<std::string>& names);

/// The outermost `ifdef .. `endif chains written in @p module.
std::vector<ByteRange> conditional_chains(const Document& doc,
                                          const slang::syntax::ModuleDeclarationSyntax& module);

/// Declares @p lines in @p module: below the last declaration that comes before
/// every member @p uses says needs them, else below the module's header.  Never
/// inside an `ifdef, which would leave them undeclared in other builds.
Edit declare(const Document& doc, const slang::syntax::ModuleDeclarationSyntax& module,
             const std::function<bool(const slang::syntax::MemberSyntax&)>& uses,
             const std::vector<std::string>& lines);

} // namespace syntax_edit
