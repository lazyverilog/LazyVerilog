#include "completion.hpp"
#include "../design_units.hpp"
#include "../name_resolver.hpp"
#include "../module_facts.hpp"
#include "../quiet_text.hpp"
#include "../dynamic_file_index.hpp"
#include "../syntax_index.hpp"
#include "../syntax_index_shared.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <slang/parsing/TokenKind.h>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

// ── Completion context ────────────────────────────────────────────────────────

enum class CompletionContextKind {
    Identifier,    // a name with nothing before it, and keywords
    MemberAccess,  // foo.
    PackageScope,  // pkg::
    NamedPort,     // .portname inside module instantiation ( )
    Parameter,     // .param inside #( ) of a module
    Argument,      // .arg of a call, .PARAM inside #( ) of a class
    Macro,         // `
    IncludeFile,   // `include "
    BaseClass,     // after extends / implements
    EventControl,  // inside @( ... )
};

/// A place in the source, by what can be written there: bits, for a word stands in several.
namespace at {
constexpr unsigned kFile = 1;       // outside of every unit
constexpr unsigned kModule = 2;     // in a module, an interface, a package, ...
constexpr unsigned kStatement = 4;  // in a procedure or a subroutine
constexpr unsigned kClass = 8;
constexpr unsigned kCovergroup = 16;
constexpr unsigned kEvent = 32;     // in `@( ... )`
constexpr unsigned kCode = kModule | kStatement | kClass;
constexpr unsigned kAnywhere = ~0u; // nothing tells
} // namespace at

struct CompletionContext {
    CompletionContextKind kind{CompletionContextKind::Identifier};
    std::string prefix;     // text already typed (for prefix/fuzzy matching)
    std::string scope_name; // the module whose port or parameter is named
    unsigned place{at::kAnywhere}; ///< of `at`
    bool after_virtual{false};
    std::optional<size_t> closes; ///< of a label, `endtask : na|`: where the `end` word is
    int line{0}; // 0-based cursor line
    int col{0};  // 0-based cursor column
    // IncludeFile: UTF-16 columns from the cursor to the closing '"' on the
    // same line, when there is one (an editor's auto-closed quote).
    std::optional<int> include_closing_quote;
    // What the list around the cursor gives by name already (NamedPort / Parameter / Argument)
    std::unordered_set<std::string> given;
};

// ── Text helpers ──────────────────────────────────────────────────────────────

// Convert 0-based LSP (line, character) to byte offset in text.
//
// `character` is a UTF-16 code unit count, not a byte count, so it cannot be
// added to the line start directly -- see lsp_position_to_byte_offset().
static size_t position_to_offset(const std::string& text, int line, int col) {
    return std::min(lsp_position_to_byte_offset(text, line, col), text.size());
}

// Read an identifier backwards from pos. Returns the word in forward order;
// updates pos to the new start (before the word).
static std::string backward_read_word(const std::string& text, size_t& pos) {
    const size_t end = pos;
    while (pos > 0 && is_identifier_char(text[pos - 1]))
        --pos;
    return text.substr(pos, end - pos);
}

static void backward_skip_ws(const std::string& text, size_t& pos) {
    while (pos > 0 && std::isspace((unsigned char)text[pos - 1]))
        --pos;
}

/// How far an `include path is looked for either side of the cursor: a huge
/// one-line netlist must not make every completion scan its line.
static constexpr size_t kIncludePathScanBytes = 512;

/// The offset just past the opening '"' when @p offset is inside an
/// `include "… path on its line, else nullopt.
static std::optional<size_t> include_path_start(const std::string& text, size_t offset) {
    const size_t floor = offset > kIncludePathScanBytes ? offset - kIncludePathScanBytes : 0;
    size_t quote = offset;
    while (quote > floor && text[quote - 1] != '"' && text[quote - 1] != '\n')
        --quote;
    if (quote == 0 || text[quote - 1] != '"')
        return std::nullopt;
    size_t tmp = quote - 1;
    backward_skip_ws(text, tmp);
    const std::string kw = backward_read_word(text, tmp);
    if (kw == "include" && tmp > 0 && text[tmp - 1] == '`')
        return quote;
    return std::nullopt;
}

static slang::BufferID completion_document_buffer(const slang::syntax::SyntaxTree& tree) {
    auto start = tree.root().sourceRange().start();
    if (!start.valid())
        return slang::BufferID{};
    start = tree.sourceManager().getFullyExpandedLoc(start); // a macro may write it

    // The first token of the tree belongs to an `include`d header whenever the
    // file opens with an include that carries declarations.  The document the
    // user is editing is the root of that include chain, so walk out of every
    // included buffer instead of trusting the first token's buffer.
    const auto& sm = tree.sourceManager();
    auto buffer = start.buffer();
    while (buffer.valid()) {
        const auto included_from = sm.getIncludedFrom(buffer);
        if (!included_from.valid())
            break;
        buffer = included_from.buffer();
    }
    return buffer;
}

/// The places of a tree in the text being edited: an offset for what stands in it, a macro's
/// call and its arguments included, and none for what is in a file it `include`s.
struct DocumentPlaces {
    const slang::SourceManager& sm;
    slang::BufferID buffer;

    explicit DocumentPlaces(const slang::syntax::SyntaxTree& tree)
        : sm(tree.sourceManager()), buffer(completion_document_buffer(tree)) {}

    std::optional<size_t> start(const slang::parsing::Token& token) const {
        if (!token || token.isMissing())
            return std::nullopt;
        return offset_of(token.location(), Edge::Begin);
    }
    std::optional<size_t> end(const slang::parsing::Token& token) const {
        if (!token || token.isMissing())
            return std::nullopt;
        return offset_of(token.location() + token.rawText().size(), Edge::End);
    }
    bool between(const slang::parsing::Token& open, const slang::parsing::Token& close,
                 size_t offset) const {
        const auto from = end(open);
        const auto to = start(close);
        return from && *from <= offset && (!to || offset <= *to);
    }
    /// How long @p node is, when @p offset is in it.
    std::optional<size_t> width_around(const slang::syntax::SyntaxNode& node, size_t offset) const {
        const auto range = node.sourceRange();
        const auto from = offset_of(range.start(), Edge::Begin);
        const auto to = offset_of(range.end(), Edge::End);
        if (!from || !to || *from > offset || offset > *to)
            return std::nullopt;
        return *to - *from;
    }

  private:
    /// `` `uvm_info("ID", $sformatf("%0h", item.|), UVM_LOW) `` has the value where it is typed.
    std::optional<size_t> offset_of(slang::SourceLocation location, Edge edge) const {
        location = written_at(sm, location, edge);
        if (!location.valid() || location.buffer() != buffer)
            return std::nullopt;
        return location.offset();
    }
};

struct NamedArgumentSyntaxContext {
    CompletionContextKind kind{CompletionContextKind::Identifier};
    std::string scope_name;
    std::unordered_set<std::string> given;
};

/// Finds what syntax_named_argument_context_at_dot() answers: of lists in each other, as of
/// `.p(f(.a(1)))`, the innermost, which is visited first.
struct NamedArgumentVisitor : slang::syntax::SyntaxVisitor<NamedArgumentVisitor> {
    DocumentPlaces places;
    size_t dot;
    std::string_view type;
    std::optional<NamedArgumentSyntaxContext> result;

    NamedArgumentVisitor(const slang::syntax::SyntaxTree& tree, size_t dot) : places(tree), dot(dot) {}

    /// @p list are Named arguments, among others, of what starts with @p open.
    template <typename Named, typename List>
    bool take(CompletionContextKind kind, const slang::syntax::SyntaxNode& node, const List& list,
              const slang::parsing::Token& open, const slang::parsing::Token& close) {
        bool here = places.between(open, close, dot) || places.width_around(node, dot);
        std::unordered_set<std::string> before;
        for (const auto* each : list)
            if (const auto* named = each ? each->template as_if<Named>() : nullptr) {
                const auto at = places.start(named->dot);
                here |= at == dot;
                if (at && *at < dot && named->name && !named->name.isMissing())
                    before.emplace(named->name.valueText());
            }
        if (here)
            result = {kind, std::string(type), std::move(before)};
        return here;
    }

    void handle(const slang::syntax::HierarchyInstantiationSyntax& node) {
        if (result)
            return;
        type = node.type.valueText();
        visitDefault(node);
        type = {};
    }

    void handle(const slang::syntax::ParameterValueAssignmentSyntax& node) {
        visitDefault(node);
        if (!result)
            take<slang::syntax::NamedParamAssignmentSyntax>(
                node.parent && node.parent->kind == slang::syntax::SyntaxKind::HierarchyInstantiation
                    ? CompletionContextKind::Parameter
                    : CompletionContextKind::Argument,
                node, node.parameters, node.openParen, node.closeParen);
    }

    void handle(const slang::syntax::HierarchicalInstanceSyntax& node) {
        visitDefault(node);
        if (!result && !type.empty())
            take<slang::syntax::NamedPortConnectionSyntax>(CompletionContextKind::NamedPort, node,
                                                           node.connections, node.openParen,
                                                           node.closeParen);
    }

    void handle(const slang::syntax::ArgumentListSyntax& node) {
        visitDefault(node);
        if (!result)
            take<slang::syntax::NamedArgumentSyntax>(CompletionContextKind::Argument, node,
                                                     node.parameters, node.openParen,
                                                     node.closeParen);
    }
};

/// The list of an instance, a call or a class whose named argument the dot at @p dot begins.
static std::optional<NamedArgumentSyntaxContext>
syntax_named_argument_context_at_dot(const slang::syntax::SyntaxTree& tree, size_t dot) {
    NamedArgumentVisitor visitor(tree, dot);
    tree.root().visit(visitor);
    return std::move(visitor.result);
}

/// The `(` whose list the end of @p text is in, or its size.  @p text is
/// only_code(), and no event control holds a `;`.
static size_t find_opening_paren(const std::string& text) {
    int depth = 0;
    for (size_t pos = text.size(); pos > 0 && text[pos - 1] != ';'; --pos) {
        const char c = text[pos - 1];
        if (c == ')')
            ++depth;
        else if (c == '(' && depth-- == 0)
            return pos - 1;
    }
    return text.size();
}

static bool paren_is_event_control(const std::string& text, size_t open) {
    size_t pos = open;
    backward_skip_ws(text, pos);
    return pos > 0 && text[pos - 1] == '@';
}

// Prefix / fuzzy match score. Returns 0 when there is no match.
// Higher score = better match.
// Score tiers: 100 = exact case-insensitive prefix (minus length penalty),
//              50  = no prefix typed (show all),
//              30  = fuzzy subsequence match.
// rank_and_sort adds scope (+30), same-type (+500), and expected-type (+1000) bonuses.
static int prefix_score(std::string_view candidate, std::string_view pre) {
    if (pre.empty()) return 50;

    // Exact case-insensitive prefix match
    if (candidate.size() >= pre.size()) {
        bool ok = true;
        for (size_t i = 0; i < pre.size(); ++i) {
            if (std::tolower((unsigned char)candidate[i]) !=
                std::tolower((unsigned char)pre[i])) {
                ok = false;
                break;
            }
        }
        if (ok) {
            // Exact label == prefix is highest; longer candidate = slightly lower
            return 100 - (int)std::min((size_t)49, candidate.size() - pre.size());
        }
    }

    // Fuzzy: all prefix chars appear in order inside candidate
    size_t pi = 0;
    for (size_t ci = 0; ci < candidate.size() && pi < pre.size(); ++ci) {
        if (std::tolower((unsigned char)candidate[ci]) ==
            std::tolower((unsigned char)pre[pi]))
            ++pi;
    }
    return (pi == pre.size()) ? 30 : 0;
}

/// A 0-based line and UTF-16 column.
static std::pair<int, int> place_in(const std::string& text, size_t offset) {
    offset = std::min(offset, text.size());
    const auto line = std::count(text.begin(), text.begin() + long(offset), '\n');
    const auto start = line == 0 ? 0 : text.rfind('\n', offset - 1) + 1;
    return {int(line), lsp_column_width(std::string_view(text).substr(start, offset - start))};
}

/// What @p offset is in, by the tree of @p state, which reads it: see Analyzer::read_at().
static unsigned place_in_tree(const DocumentState& state, size_t offset) {
    if (!state.tree)
        return at::kAnywhere;

    using namespace slang::syntax;

    struct Visitor : public SyntaxVisitor<Visitor> {
        DocumentPlaces places;
        size_t offset;
        unsigned result{at::kFile};
        size_t best_width{SIZE_MAX};

        Visitor(const SyntaxTree& tree, size_t offset) : places(tree), offset(offset) {}

        /// The word that begins @p node stands where the node does, not in it.
        void consider(const SyntaxNode& node, unsigned place) {
            if (const auto begun = places.end(node.getFirstToken()); begun && offset <= *begun)
                return;
            if (const auto width = places.width_around(node, offset);
                width && *width <= best_width) {
                best_width = *width;
                result = place;
            }
        }

        void handle(const ClassDeclarationSyntax& node) {
            consider(node, at::kClass);
            visitDefault(node);
        }

        void handle(const CovergroupDeclarationSyntax& node) {
            consider(node, at::kCovergroup);
            visitDefault(node);
        }

        void handle(const StatementSyntax& node) {
            consider(node, at::kStatement);
            visitDefault(node);
        }

        void handle(const ProceduralBlockSyntax& node) {
            consider(node, at::kStatement);
            visitDefault(node);
        }

        void handle(const FunctionDeclarationSyntax& node) {
            // The prototype is of what the subroutine is in.
            if (const auto body = places.end(node.semi); body && *body <= offset)
                consider(node, at::kStatement);
            visitDefault(node);
        }

        void handle(const ModuleDeclarationSyntax& node) {
            consider(node, at::kModule);
            visitDefault(node);
        }
    };

    Visitor visitor(*state.tree, offset);
    state.tree->root().visit(visitor);
    return visitor.result;
}

static void dedupe_completion_items(std::vector<lsCompletionItem>& items) {
    std::unordered_set<std::string> seen;
    std::vector<lsCompletionItem> deduped;
    deduped.reserve(items.size());

    for (auto& item : items) {
        // Preserve layer priority by keeping the first equivalent item.  The
        // caller appends current/open-buffer items before project-shard items,
        // so unsaved text wins over background facts without needing a flat
        // project merge.
        std::string key = item.label;
        key.push_back('\x1f');
        key += std::to_string(item.kind ? static_cast<int>(*item.kind) : -1);
        key.push_back('\x1f');
        if (item.insertText)
            key += *item.insertText;
        if (!seen.insert(std::move(key)).second)
            continue;
        deduped.push_back(std::move(item));
    }

    items = std::move(deduped);
}

// ── Item construction helper ──────────────────────────────────────────────────

static lsCompletionItem make_item(std::string label, lsCompletionItemKind kind) {
    lsCompletionItem item;
    item.label = std::move(label);
    item.kind = optional<lsCompletionItemKind>(kind);
    return item;
}

/// What can be connected in `m u (.` or overridden in `m #(.`, of the module @p ctx is in.
/// `.name(value)`.
static lsCompletionItem named_item(const std::string& name, const std::string& value,
                                   std::string detail, lsCompletionItemKind kind) {
    lsCompletionItem item;
    item.label = "." + name;
    item.filterText = optional<std::string>(name);
    item.kind = optional<lsCompletionItemKind>(kind);
    item.detail = optional<std::string>(std::move(detail));
    // Without the dot, which is the character that asked and is there already: a
    // client then replaces the word typed after it.
    item.insertText = optional<std::string>(name + "(${1:" + value + "})");
    item.insertTextFormat = optional<lsInsertTextFormat>(lsInsertTextFormat::Snippet);
    return item;
}

static std::vector<lsCompletionItem> named_argument_items(DesignUnits& units,
                                                          const CompletionContext& ctx) {
    std::vector<lsCompletionItem> items;
    const auto* unit = units.find(ctx.scope_name);
    if (!unit)
        return items;
    const bool parameters = ctx.kind == CompletionContextKind::Parameter;
    for (const auto& port : unit->module->ports) {
        // A module's parameters are among its ports.
        if (port.is_parameter() != parameters ||
            ctx.given.contains(port.name))
            continue;
        std::string detail = port.direction + (port.type.empty() ? "" : " " + port.type);
        if (!port.default_value.empty())
            detail += " = " + port.default_value;
        items.push_back(named_item(port.name, parameters ? "" : port.name, std::move(detail),
                                   parameters ? lsCompletionItemKind::Constant
                                              : lsCompletionItemKind::Field));
    }
    return items;
}

static std::vector<lsCompletionItem>
current_file_macro_items_from_ast(const DocumentState& state, bool with_backtick) {
    std::vector<lsCompletionItem> items;
    if (!state.tree)
        return items;
    std::unordered_set<std::string> seen;
    const auto& sm = state.tree->sourceManager();
    for (const auto* def : state.tree->getDefinedMacros()) {
        if (!def || !def->name || !def->name.location().valid() || !sm.isFileLoc(def->name.location()))
            continue;
        std::string name(def->name.valueText());
        if (!seen.insert(name).second)
            continue;
        auto item = make_item(with_backtick ? "`" + name : name,
                              def->formalArguments ? lsCompletionItemKind::Function
                                                   : lsCompletionItemKind::Constant);
        if (def->formalArguments) {
            std::string snippet = name + "(";
            int idx = 1;
            for (const auto* arg : def->formalArguments->args) {
                if (!arg)
                    continue;
                if (idx > 1)
                    snippet += ", ";
                snippet += "${" + std::to_string(idx++) + ":" + std::string(arg->name.valueText()) + "}";
            }
            snippet += ")";
            item.insertText = optional<std::string>(std::move(snippet));
            item.insertTextFormat = optional<lsInsertTextFormat>(lsInsertTextFormat::Snippet);
        }
        items.push_back(std::move(item));
    }
    return items;
}

// ── Providers ─────────────────────────────────────────────────────────────────

/// Every reserved word of the LRM (annex B) is in exactly one group, by where it can stand.
/// A test holds the groups against slang's own table of them.
struct KeywordGroup {
    unsigned places;
    std::initializer_list<const char*> words;
};

static const KeywordGroup kKeywords[] = {
    // clang-format off
    // Design units.
    {at::kFile, {"package","primitive","macromodule","config"}},
    {at::kFile | at::kModule,
     {"module","interface","program","checker","bind","export","timeunit",
      "timeprecision","endmodule","endinterface","endpackage","endprogram","endchecker",
      "endprimitive","endconfig","table","endtable"}},
    {at::kFile,
     {"design","instance","cell","liblist","library","use","include","incdir"}},
    // Types and declarations.
    {at::kFile | at::kCode | at::kCovergroup,
     {"logic","bit","byte","int","integer","string","input","ref"}},
    {at::kFile | at::kCode,
     {"output","inout","reg","shortint","longint","time","real","realtime","shortreal",
      "chandle","event","void","struct","union","enum",
      "packed","unsigned","signed","type","typedef","const","var","import","automatic",
      "static","virtual"}},
    {at::kFile | at::kModule | at::kClass,
     {"class","endclass","task","parameter","localparam","constraint",
      "covergroup","extern"}},
    {at::kFile | at::kModule | at::kClass | at::kCovergroup, {"function"}},
    {at::kFile | at::kCode, {"endfunction","endtask"}},
    {at::kFile | at::kModule, {"wire","let","nettype","context"}},
    {at::kModule | at::kStatement, {"final","property","sequence"}}, // `assert final`
    {at::kModule,
     {"assign","always","always_comb","always_ff","always_latch","initial",
      "generate","endgenerate","genvar","modport","defparam","specparam","alias",
      "specify","endspecify","clocking","endclocking","global","endproperty",
      "endsequence","restrict","uwire","wand","wor","tri","tri0","tri1",
      "triand","trior","trireg","supply0","supply1","interconnect","vectored","scalared",
      "small","medium","large","strong0","strong1","pull0","pull1","weak0","weak1",
      "highz0","highz1","buf","bufif0","bufif1","not","notif0","notif1","nand","nor",
      "xor","xnor","cmos","nmos","pmos","rcmos","rnmos","rpmos","tran","tranif0",
      "tranif1","rtran","rtranif0","rtranif1","pullup","pulldown","ifnone","noshowcancelled",
      "showcancelled","pulsestyle_ondetect","pulsestyle_onevent","forkjoin",
      "untyped"}},
    {at::kClass,
     {"rand","randc","protected","extends","implements"}},
    {at::kModule | at::kClass | at::kCovergroup, {"endgroup"}},
    {at::kModule | at::kClass, {"pure"}},
    // Statements.  A generate block is written with some of them.
    {at::kModule | at::kStatement,
     {"if","else","for","case","endcase","begin","end","assert","assume","cover",
      "expect"}},
    {at::kStatement,
     {"casez","casex","unique","unique0","priority","foreach","while","do","repeat",
      "forever","return","break","continue","fork","join","join_any","join_none","wait",
      "wait_order","randcase","randsequence","deassign","force","release"}},
    // Values.
    {at::kCode, {"new","this","super","null","tagged","matches","dist"}},
    {at::kCode | at::kCovergroup, {"inside","default","with"}},
    {at::kCode | at::kCovergroup | at::kEvent, {"iff"}},
    {at::kClass | at::kStatement, {"local","solve","before","soft"}}, // also of `randomize() with {`
    // Events, properties and sequences.
    {at::kModule | at::kStatement | at::kEvent, {"posedge","negedge","edge","or","and"}},
    {at::kModule | at::kStatement,
     {"disable","throughout","within","intersect","first_match","until","until_with",
      "s_until","s_until_with","nexttime","s_nexttime","eventually","s_eventually",
      "s_always","implies","strong","weak","accept_on","reject_on","sync_accept_on",
      "sync_reject_on"}},
    // Coverage.
    {at::kCovergroup,
     {"coverpoint","cross","bins","illegal_bins","ignore_bins","wildcard","binsof"}},
    // clang-format on
};

/// Words of a covergroup that are not reserved, and the two that start most processes.
static const KeywordGroup kPhrases[] = {
    {at::kCovergroup, {"option", "type_option"}},
    {at::kStatement, {"@(posedge", "@(negedge"}},
};

static void append_keywords(unsigned place, std::vector<lsCompletionItem>& items) {
    const auto append = [&](const KeywordGroup& group) {
        if (group.places & place)
            for (const char* word : group.words)
                items.push_back(make_item(word, lsCompletionItemKind::Keyword));
    };
    std::ranges::for_each(kKeywords, append);
    std::ranges::for_each(kPhrases, append);
}

static lsCompletionItem macro_item(const MacroEntry& mac) {
    auto item = make_item(mac.name, mac.is_function_like ? lsCompletionItemKind::Function
                                                         : lsCompletionItemKind::Constant);
    if (mac.is_function_like && !mac.params.empty()) {
        std::string snip = mac.name + "(";
        for (size_t i = 0; i < mac.params.size(); ++i) {
            if (i) snip += ", ";
            snip += "${" + std::to_string(i + 1) + ":" + mac.params[i] + "}";
        }
        snip += ")";
        item.insertText = optional<std::string>(std::move(snip));
        item.insertTextFormat = optional<lsInsertTextFormat>(lsInsertTextFormat::Snippet);
    }
    return item;
}

/// The classes @p index declares, to extend one.
static void append_classes(const SyntaxIndex& index, std::vector<lsCompletionItem>& items) {
    for (const auto& cls : index.classes) {
        auto item = make_item(cls.name, lsCompletionItemKind::Class);
        item.detail = optional<std::string>(
            cls.parent_scope.empty() ? "class" : "class in " + cls.parent_scope);
        items.push_back(std::move(item));
    }
}

/// The system tasks and functions of the LRM (20, 21), without the optional ones of its
/// annex.  A task is a statement and a
/// function a value, and a value stands in any scope (`localparam int W = $clog2(N);`),
/// so no keyword context has a list of its own.
static void append_system_names(std::vector<lsCompletionItem>& items) {
    // clang-format off
    static constexpr std::string_view kNames[] = {
        "$acos", "$acosh", "$asin", "$asinh", "$assertcontrol", "$assertfailoff",
        "$assertfailon", "$assertkill", "$assertnonvacuouson", "$assertoff", "$asserton",
        "$assertpassoff", "$assertpasson", "$assertvacuousoff", "$async$and$array",
        "$async$and$plane", "$async$nand$array", "$async$nand$plane", "$async$nor$array",
        "$async$nor$plane", "$async$or$array", "$async$or$plane", "$atan", "$atan2", "$atanh",
        "$bits", "$bitstoreal", "$bitstoshortreal", "$cast", "$ceil", "$changed",
        "$changed_gclk", "$changing_gclk", "$clog2", "$cos", "$cosh", "$countbits",
        "$countones", "$coverage_control", "$coverage_get", "$coverage_get_max",
        "$coverage_merge", "$coverage_save", "$dimensions", "$display", "$displayb",
        "$displayh", "$displayo", "$dist_chi_square", "$dist_erlang", "$dist_exponential",
        "$dist_normal", "$dist_poisson", "$dist_t", "$dist_uniform", "$dumpall", "$dumpfile",
        "$dumpflush", "$dumplimit", "$dumpoff", "$dumpon", "$dumpports", "$dumpportsall",
        "$dumpportsflush", "$dumpportslimit", "$dumpportsoff", "$dumpportson", "$dumpvars",
        "$error", "$exit", "$exp", "$falling_gclk", "$fatal", "$fclose", "$fdisplay",
        "$fdisplayb", "$fdisplayh", "$fdisplayo", "$fell", "$fell_gclk", "$feof", "$ferror",
        "$fflush", "$fgetc", "$fgets", "$finish", "$floor", "$fmonitor", "$fmonitorb",
        "$fmonitorh", "$fmonitoro", "$fopen", "$fread", "$fscanf", "$fseek", "$fstrobe",
        "$fstrobeb", "$fstrobeh", "$fstrobeo", "$ftell", "$future_gclk", "$fwrite", "$fwriteb",
        "$fwriteh", "$fwriteo", "$get_coverage", "$global_clock", "$high", "$hypot",
        "$increment", "$inferred_clock", "$inferred_disable", "$info", "$isunbounded",
        "$isunknown", "$itor", "$left", "$ln", "$load_coverage_db", "$log10", "$low",
        "$monitor", "$monitorb", "$monitorh", "$monitoro", "$monitoroff", "$monitoron",
        "$onehot", "$onehot0", "$past", "$past_gclk", "$pow", "$printtimescale", "$q_add",
        "$q_exam", "$q_full", "$q_initialize", "$q_remove", "$random", "$readmemb", "$readmemh",
        "$realtime", "$realtobits", "$rewind", "$right", "$rising_gclk", "$rose", "$rose_gclk",
        "$rtoi", "$sampled", "$sdf_annotate", "$set_coverage_db_name", "$sformat", "$sformatf",
        "$shortrealtobits", "$signed", "$sin", "$sinh", "$size", "$sqrt", "$sscanf", "$stable",
        "$stable_gclk", "$stacktrace", "$steady_gclk", "$stime", "$stop", "$strobe", "$strobeb",
        "$strobeh", "$strobeo", "$swrite", "$swriteb", "$swriteh", "$swriteo",
        "$sync$and$array", "$sync$and$plane", "$sync$nand$array", "$sync$nand$plane",
        "$sync$nor$array", "$sync$nor$plane", "$sync$or$array", "$sync$or$plane", "$system",
        "$tan", "$tanh", "$test$plusargs", "$time", "$timeformat", "$timeprecision",
        "$timeunit", "$typename", "$ungetc", "$unpacked_dimensions", "$unsigned", "$urandom",
        "$urandom_range", "$value$plusargs", "$warning", "$write", "$writeb", "$writeh",
        "$writememb", "$writememh", "$writeo",
    };
    // clang-format on
    for (const auto name : kNames)
        items.push_back(make_item(std::string(name), lsCompletionItemKind::Function));
}

static void append_snippets(unsigned place, std::vector<lsCompletionItem>& items) {
    struct Snippet {
        unsigned places;
        const char* label;
        const char* body;
    };
    // clang-format off
    static const Snippet kSnippets[] = {
        {at::kFile, "module",         "module ${1:name} (\n    $0\n);\n\nendmodule"},
        {at::kFile, "interface",      "interface ${1:name} (\n    $0\n);\n\nendinterface"},
        {at::kFile, "package",        "package ${1:name};\n    $0\nendpackage"},
        {at::kFile | at::kModule | at::kClass, "class",
                                      "class ${1:name};\n    $0\nendclass"},
        {at::kFile | at::kModule | at::kClass, "function",
                                      "function ${1:void} ${2:name}($3);\n    $0\nendfunction"},
        {at::kFile | at::kModule | at::kClass, "task",
                                      "task ${1:name}($2);\n    $0\nendtask"},
        {at::kModule | at::kClass, "covergroup",
                                      "covergroup ${1:name};\n    $0\nendgroup"},
        {at::kModule, "always_ff",    "always_ff @(posedge ${1:clk} or negedge ${2:rst_n}) begin\n    $0\nend"},
        {at::kModule, "always_comb",  "always_comb begin\n    $0\nend"},
        {at::kModule, "always_latch", "always_latch begin\n    $0\nend"},
        {at::kModule, "generate",     "generate\n    $0\nendgenerate"},
        {at::kStatement, "case",      "case (${1:expr})\n    default: $0\nendcase"},
        {at::kStatement, "for",       "for (int ${1:i} = 0; ${1:i} < ${2:N}; ++${1:i}) begin\n    $0\nend"},
        {at::kStatement, "foreach",   "foreach (${1:arr}[${2:i}]) begin\n    $0\nend"},
    };
    // clang-format on
    for (const auto& snippet : kSnippets) {
        if (!(snippet.places & place))
            continue;
        auto item = make_item(snippet.label, lsCompletionItemKind::Snippet);
        item.detail = optional<std::string>("snippet");
        item.insertText = optional<std::string>(snippet.body);
        item.insertTextFormat = optional<lsInsertTextFormat>(lsInsertTextFormat::Snippet);
        items.push_back(std::move(item));
    }
}

// ── `include "…" files (#214) ──────────────────────────────────────────────────
//
// clang's CodeCompleteIncludedFile: the including file's own directory, then
// its project's +incdir+ directories, each listed one level deep, then headers
// the filelist names.  Typing "sub/" lists that subdirectory of each of them.

namespace {

struct IncludeDirListing {
    std::vector<std::string> files;
    std::vector<std::string> dirs;
    bool over_cap = false; // skipped whole: see kIncludeDirEntryCap
};

/// A directory with more entries than this is skipped whole, not truncated:
/// clang's cap, and a partial listing would look complete.
constexpr size_t kIncludeDirEntryCap = 2500;

// Listings by directory.  Filled by the first `include completion that asks for
// a directory and dropped only by a watcher create/delete in it or a config
// reload -- never by a file change, so typing never costs a directory scan.
//
// shortcut: the watcher globs are by extension, so a new subdirectory (or a file
// no project's extensions match) is not reported and its parent's listing misses
// it until a config reload; upgrade by also watching directories if that bites.
//
// Windows: the key is the spelling, so a typed "Sub/" for an on-disk "sub" lists
// fine (the filesystem ignores case) but is keyed apart from the watcher's
// canonical "sub" and misses its invalidation until a config reload.
struct IncludeDirCache {
    /// Above this many directories (missing ones included) the map is dropped
    /// rather than grown, as NormalizedPathCache::kMaxEntries.
    static constexpr size_t kMaxEntries = 1u << 14;

    using Key = std::filesystem::path::string_type;
    /// Lets note_include_dir_file() look a parent up by string_view, unallocated.
    struct KeyHash {
        using is_transparent = void;
        size_t operator()(std::basic_string_view<Key::value_type> s) const {
            return std::hash<std::basic_string_view<Key::value_type>>{}(s);
        }
    };

    std::mutex mutex;
    // Keyed by the native spelling: no UTF-16 -> UTF-8 conversion per lookup.
    std::unordered_map<Key, std::shared_ptr<const IncludeDirListing>, KeyHash, std::equal_to<>>
        by_dir;
    // Bumped by every invalidation, so a listing that raced one is not stored.
    uint64_t generation = 0;
    size_t listings = 0;
};

IncludeDirCache& include_dir_cache() {
    static IncludeDirCache cache;
    return cache;
}

/// @p base (normalized, as the parse inputs and the watcher handler hold it)
/// joined with the typed @p dir_part ("sub/" or empty) by string, not by
/// std::filesystem::path: a warm request does this per +incdir+, and with
/// path's operator/, lexically_normal() and string() 256 of them took ~6 ms on
/// Windows against ~1 ms this way.
std::filesystem::path::string_type include_dir_key(const std::filesystem::path& base,
                                                   std::string_view dir_part) {
    auto key = base.native();
    bool dots = false;
    // Segment by segment, so "sub/", "sub" and "sub//" are one directory.
    for (size_t start = 0; start < dir_part.size();) {
        size_t end = dir_part.find_first_of("/\\", start);
        if (end == std::string_view::npos)
            end = dir_part.size();
        if (end > start) {
            const auto segment = dir_part.substr(start, end - start);
            dots = dots || segment == "." || segment == "..";
            key.push_back(std::filesystem::path::preferred_separator);
            key += std::filesystem::path(segment).native();
        }
        start = end + 1;
    }
    // "../common/" must key as the watcher's normalized parent does; only then
    // is the path API worth paying for.
    if (dots) {
        key = std::filesystem::path(key).lexically_normal().native();
        if (key.size() > 1 && (key.back() == '/' || key.back() == '\\'))
            key.pop_back();
    }
    return key;
}

/// One directory_iterator pass over @p key: no recursion, and nothing but what
/// each entry itself reports.  A missing directory lists empty.
std::shared_ptr<const IncludeDirListing>
list_include_dir(const std::filesystem::path::string_type& key) {
    auto listing = std::make_shared<IncludeDirListing>();
    std::error_code ec;
    size_t entries = 0;
    for (std::filesystem::directory_iterator
             it(key, std::filesystem::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (++entries > kIncludeDirEntryCap) {
            std::cerr << "[lazyverilog] `include completion skips "
                      << std::filesystem::path(key).string() << ": over "
                      << kIncludeDirEntryCap << " entries\n";
            auto skipped = std::make_shared<IncludeDirListing>();
            skipped->over_cap = true;
            return skipped;
        }
        std::string name = it->path().filename().string();
        if (name.empty() || name.front() == '.') // .git, .cache
            continue;
        std::error_code type_ec;
        (it->is_directory(type_ec) ? listing->dirs : listing->files).push_back(std::move(name));
    }
    std::sort(listing->files.begin(), listing->files.end());
    std::sort(listing->dirs.begin(), listing->dirs.end());
    return listing;
}

/// The listing of each of @p keys, in order.  One lock for all hits, since a
/// warm request asks for every +incdir+; misses are listed outside it.
std::vector<std::shared_ptr<const IncludeDirListing>>
include_dir_listings(const std::vector<std::filesystem::path::string_type>& keys) {
    auto& cache = include_dir_cache();
    std::vector<std::shared_ptr<const IncludeDirListing>> listings(keys.size());
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(cache.mutex);
        for (size_t i = 0; i < keys.size(); ++i)
            if (const auto it = cache.by_dir.find(keys[i]); it != cache.by_dir.end())
                listings[i] = it->second;
        generation = cache.generation;
    }
    for (size_t i = 0; i < keys.size(); ++i) {
        if (listings[i])
            continue;
        listings[i] = list_include_dir(keys[i]);
        std::lock_guard<std::mutex> lock(cache.mutex);
        ++cache.listings;
        // Not stored when an invalidation ran meanwhile: it may be about this one.
        if (cache.generation != generation)
            continue;
        if (cache.by_dir.size() >= IncludeDirCache::kMaxEntries)
            cache.by_dir.clear();
        listings[i] = cache.by_dir.try_emplace(keys[i], listings[i]).first->second;
    }
    return listings;
}

/// `include "…" items for the cursor.  Reads no index, AST or snapshot: only
/// the cached listings, the file's parse inputs and the filelist.
std::vector<lsCompletionItem> include_file_items(const DocumentState& state,
                                                 const CompletionContext& ctx,
                                                 const Analyzer& analyzer,
                                                 const DesignConfig& design) {
    const std::string_view typed = ctx.prefix;
#ifdef _WIN32
    const size_t slash = typed.find_last_of("/\\");
#else
    const size_t slash = typed.rfind('/');
#endif
    const std::string dir_part(slash == std::string_view::npos ? std::string_view{}
                                                               : typed.substr(0, slash + 1));
    const std::string_view name_part =
        slash == std::string_view::npos ? typed : typed.substr(slash + 1);

    // Replaces everything typed inside the quotes, so "sub/x" becomes
    // "sub/x.svh" rather than "sub/sub/x.svh".  A file also replaces what
    // follows the cursor through the closing quote -- an editor's auto-closed
    // one, or the rest of a path being changed -- so it does not end up doubled;
    // a folder keeps that quote, since completion goes on inside it.
    lsRange range;
    range.start = lsPosition(ctx.line, ctx.col - lsp_column_width(typed));
    range.end = lsPosition(ctx.line, ctx.col);
    lsRange folder_range = range;
    if (ctx.include_closing_quote) {
        folder_range.end.character += *ctx.include_closing_quote;
        range.end.character = folder_range.end.character + 1;
    }

    std::vector<lsCompletionItem> items;
    std::unordered_set<std::string> seen; // the inserted text: the first source wins
    // Sort bands: headers, then directories, then sources (UVM includes .sv).
    const auto add = [&](std::string_view name, bool folder, char band) {
        if (prefix_score(name, name_part) == 0)
            return;
        std::string text = dir_part;
        text += name;
        lsTextEdit edit;
        edit.range = folder ? folder_range : range;
        edit.newText = text + (folder ? "/" : "\"");
        if (!seen.insert(edit.newText).second)
            return;
        lsCompletionItem item;
        item.label = folder ? std::string(name) + "/" : std::string(name);
        item.kind = optional<lsCompletionItemKind>(folder ? lsCompletionItemKind::Folder
                                                          : lsCompletionItemKind::File);
        item.sortText = optional<std::string>(band + item.label);
        item.filterText = optional<std::string>(std::move(text));
        item.textEdit = optional<lsTextEdit>(std::move(edit));
        if (folder) {
            // Accepting "sub/" opens the menu again for what is inside it; "/" is
            // not a trigger character because it also starts every comment.
            lsCommandWithAny next;
            next.title = "Suggest";
            next.command = "editor.action.triggerSuggest";
            item.command = optional<lsCommandWithAny>(std::move(next));
        }
        items.push_back(std::move(item));
    };

    const auto inputs = analyzer.parse_inputs();
    std::vector<std::filesystem::path> bases;
    if (!state.normalized_path.empty())
        bases.push_back(std::filesystem::path(state.normalized_path).parent_path());
    if (inputs) {
        const auto& dirs = inputs->for_path(state.normalized_path).include_dir_paths;
        bases.insert(bases.end(), dirs.begin(), dirs.end());
    }
    std::vector<std::filesystem::path::string_type> keys;
    keys.reserve(bases.size());
    for (const auto& base : bases)
        keys.push_back(include_dir_key(base, dir_part));
    for (const auto& listing : include_dir_listings(keys)) {
        for (const auto& name : listing->files) {
            const auto kind = classify_hdl_path(std::string_view(name), design);
            if (kind == HdlFileKind::Header || kind == HdlFileKind::Source)
                add(name, false, kind == HdlFileKind::Header ? '0' : '2');
        }
        for (const auto& name : listing->dirs)
            add(name, true, '1');
    }

    // Headers the filelist names, by file name as before: only the file's own
    // project's, and those under no project, the rule references use.  Asked
    // per directory, never by path prefix: a nested project's headers sit under
    // the outer root and are not its own.  The resolver answers by directory,
    // so headers sharing one ask it once.
    if (dir_part.empty()) {
        const auto root =
            inputs ? inputs->project_root_for(state.normalized_path) : std::filesystem::path{};
        const auto files = analyzer.extra_files();
        std::unordered_map<std::string_view, bool> admitted; // views into files
        for (const auto& path : files) {
            if (classify_hdl_path(std::string_view(path), design) != HdlFileKind::Header)
                continue;
            if (!root.empty()) {
                const std::string_view view(path);
                const auto [it, fresh] =
                    admitted.try_emplace(view.substr(0, view.find_last_of("/\\")), true);
                if (fresh) {
                    const auto owner = inputs->project_root_for(path);
                    it->second = owner.empty() || owner == root;
                }
                if (!it->second)
                    continue;
            }
            add(std::filesystem::path(path).filename().string(), false, '0');
        }
    }

    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        return *a.sortText < *b.sortText;
    });
    return items;
}

} // namespace

void invalidate_include_dir_listing(const std::filesystem::path& dir) {
    auto& cache = include_dir_cache();
    const auto key = include_dir_key(dir, {});
    std::lock_guard<std::mutex> lock(cache.mutex);
    ++cache.generation;
    cache.by_dir.erase(key);
}

void note_include_dir_file(const std::string& uri) {
    auto& cache = include_dir_cache();
    {
        // The usual answer, and it costs one uncontended lock: no listing yet.
        std::lock_guard<std::mutex> lock(cache.mutex);
        if (cache.by_dir.empty())
            return;
    }
    // As the watcher handler spells the parent (memoized).
    const auto file = normalize_filesystem_path(path_from_file_uri(uri));
    const auto& native = file.native();
#ifdef _WIN32
    const size_t sep = native.find_last_of(L"/\\");
#else
    const size_t sep = native.rfind('/');
#endif
    if (sep == std::filesystem::path::string_type::npos || sep + 1 >= native.size() ||
        native[sep + 1] == '.') // dot files are never listed
        return;
    // Looked up by view: nothing is allocated for a directory never listed.
    const std::basic_string_view<std::filesystem::path::value_type> dir(native.data(), sep);
    std::lock_guard<std::mutex> lock(cache.mutex);
    const auto it = cache.by_dir.find(dir);
    if (it == cache.by_dir.end() || it->second->over_cap)
        return;
    const auto& files = it->second->files;
    if (std::binary_search(files.begin(), files.end(), file.filename().string()))
        return;
    ++cache.generation;
    cache.by_dir.erase(it);
}

void invalidate_include_dir_listings() {
    auto& cache = include_dir_cache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    ++cache.generation;
    cache.by_dir.clear();
}

size_t include_dir_listing_count() {
    auto& cache = include_dir_cache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    return cache.listings;
}

std::shared_ptr<const DocumentState>
completion_document_state(const Analyzer& analyzer, const lsTextDocumentPositionParams& params,
                          std::chrono::milliseconds budget) {
    const auto& uri = params.textDocument.uri.raw_uri_;
    auto latest = analyzer.get_state(uri);
    if (!latest)
        return latest;
    // Plain identifier typing answers from the placeholder, as it always did:
    // only a `.`, `::` or `` ` `` context reads the tree, and nvim-cmp asks on
    // every identifier keystroke while the request thread serves one at a time.
    size_t pos = position_to_offset(latest->text, params.position.line, params.position.character);
    while (pos > 0 && is_identifier_char(latest->text[pos - 1]))
        --pos;
    const char before = pos > 0 ? latest->text[pos - 1] : '\0';
    if (before != '.' && before != ':' && before != '`')
        return latest;
    // `include "defs. -- a path, answered without the tree.
    if (before == '.' && include_path_start(latest->text, pos))
        return latest;
    // What a dot leads to is asked of a parse that read it: one more, when the file's own
    // did not.
    const auto reading = [&](std::shared_ptr<const DocumentState> state) {
        return before == '`' || state->parse_time > budget ? state : analyzer.read_at(state, pos);
    };
    if (latest->tree)
        return reading(latest);
    // Waiting only pays when the parse can land inside the budget, counted
    // from the oldest edit still unparsed: a file whose last parse took longer,
    // or a worker already that far behind, would only add the budget to the
    // keystroke.
    const auto behind = std::chrono::steady_clock::now() - latest->enqueued_at;
    if (latest->enqueued_at != std::chrono::steady_clock::time_point{} && behind >= budget)
        return latest;
    if (latest->previous_parsed && latest->previous_parsed->parse_time > budget)
        return latest;
    const auto remaining = latest->enqueued_at != std::chrono::steady_clock::time_point{}
                               ? std::chrono::duration_cast<std::chrono::milliseconds>(budget - behind)
                               : budget;
    auto parsed = analyzer.get_parsed_state(uri, remaining);
    latest = analyzer.get_state(uri);
    return parsed && latest && parsed->text == latest->text ? reading(parsed) : latest;
}

// ── Project macros ────────────────────────────────────────────────────────────

/// A name in a uvm_component method can be one of hundreds that it inherits, and
/// a project can define thousands of macros: the best this many are sent, with
/// `isIncomplete`, and the client asks again as the prefix grows.
static constexpr size_t kMaxCompletionItems = 200;

/// Every macro the asking file's project defines, in any of its files.  A file
/// in no project gets none: it keeps only what its own includes reach, which
/// the AST pass already offers.
///
/// At most @p limit are offered, best prefix match first; returns whether any
/// were left out.
static bool append_project_macro_items(const DocumentState& state, const CompletionContext& ctx,
                                       const Analyzer& analyzer, size_t limit,
                                       std::vector<lsCompletionItem>& items) {
    const auto inputs = analyzer.parse_inputs();
    if (!inputs || state.normalized_path.empty())
        return false;
    const std::string root = inputs->project_root_for(state.normalized_path).string();
    const auto snapshot = analyzer.project_index_snapshot();
    if (root.empty() || !snapshot)
        return false;
    // An edit to a listed file republishes the snapshot, and with it the macro
    // list, per keystroke.  Which project a directory is in does not change
    // with it -- only with the project inputs, replaced on any config change,
    // or the resolver's generation -- so remember it across snapshots: the
    // resolver re-stats every ancestor of a directory with no config every few
    // seconds, and on a network filesystem those are round trips.
    //
    // shortcut: a config written where no request or parse looks, with no
    // watcher event, is seen only once something re-stats that directory (the
    // resolver's own backstop is per lookup, and the memo makes none); upgrade
    // to an expiring memo if clients without file watching matter.
    static std::mutex memo_mutex;
    static std::shared_ptr<const ProjectParseInputs> memo_inputs;
    static uint64_t memo_generation = 0;
    static std::unordered_map<std::string, std::string> memo_roots; // directory -> root
    // root -> its last macros, which the next snapshot reuses if its shards
    // hold the same ones.  Dropped with memo_roots, so a vanished root's shards
    // are not kept.
    static std::unordered_map<std::string, std::shared_ptr<const ProjectMacros>> memo_macros;
    const uint64_t generation = inputs->root_generation();
    const auto refresh_memo_locked = [&] {
        if (memo_inputs != inputs || memo_generation != generation) {
            memo_inputs = inputs;
            memo_generation = generation;
            memo_roots.clear();
            memo_macros.clear();
        }
    };
    std::shared_ptr<const ProjectMacros> previous;
    {
        std::lock_guard<std::mutex> lock(memo_mutex);
        refresh_memo_locked();
        if (const auto it = memo_macros.find(root); it != memo_macros.end())
            previous = it->second;
    }
    const auto macros = snapshot->project_macros(root, generation, [&](const std::string& path) {
        const std::string dir = std::filesystem::path(path).parent_path().string();
        {
            std::lock_guard<std::mutex> lock(memo_mutex);
            refresh_memo_locked();
            if (const auto it = memo_roots.find(dir); it != memo_roots.end())
                return it->second;
        }
        std::string found = inputs->project_root_for(path).string();
        std::lock_guard<std::mutex> lock(memo_mutex);
        if (memo_inputs == inputs && memo_generation == generation)
            memo_roots.emplace(dir, found);
        return found;
    }, previous);
    if (macros != previous) {
        std::lock_guard<std::mutex> lock(memo_mutex);
        if (memo_inputs == inputs && memo_generation == generation)
            memo_macros[root] = macros;
    }
    std::vector<std::pair<int, const MacroEntry*>> matches;
    // Every prefix match outscores every fuzzy one (prefix_score()), so when
    // more than @p limit names start with the prefix the answer is the best of
    // those: a binary search, not a scan.  Otherwise fuzzy matches may fill the
    // rest, and only a scan finds them.
    const auto prefixed = macros->prefix_range(ctx.prefix);
    if (prefixed.size() > limit && ctx.prefix.empty()) {
        // All score alike; the tie-break is the name.
        for (size_t i = 0; i < limit; ++i)
            items.push_back(macro_item(*macros->in_order[macros->order->by_name[i]]));
        return true;
    }
    if (prefixed.size() > limit) {
        for (const uint32_t i : prefixed) {
            const auto* mac = macros->in_order[i];
            matches.emplace_back(prefix_score(mac->name, ctx.prefix), mac);
        }
    } else {
        for (const auto* mac : macros->in_order)
            if (const int score = prefix_score(mac->name, ctx.prefix); score > 0)
                matches.emplace_back(score, mac);
    }
    const bool truncated = matches.size() > limit;
    if (truncated) {
        std::partial_sort(matches.begin(), matches.begin() + limit, matches.end(),
                          [](const auto& a, const auto& b) {
                              return a.first != b.first ? a.first > b.first
                                                        : a.second->name < b.second->name;
                          });
        matches.resize(limit);
    }
    for (const auto& match : matches)
        items.push_back(macro_item(*match.second));
    return truncated;
}

// ── The list ──────────────────────────────────────────────────────────────────

/// What an assignment assigns to: a name, 0-based, and how many `[i]` stand behind it.
struct Assigned {
    std::pair<int, int> name;
    int selects{0};
};

/// Of the assignment whose value, or a branch of `c ? a : b` that is its value, starts
/// behind the token that ends at @p behind.
static std::optional<Assigned> assigned_before(const DocumentState& state, size_t behind) {
    using namespace slang::syntax;
    if (!state.tree || behind == 0 || std::string_view("=?:").find(state.text[behind - 1]) ==
                                          std::string_view::npos)
        return std::nullopt;
    struct Visitor : SyntaxVisitor<Visitor> {
        DocumentPlaces places;
        size_t behind;
        const ExpressionSyntax* target{nullptr};
        Visitor(const slang::syntax::SyntaxTree& tree, size_t behind)
            : places(tree), behind(behind) {}

        bool ends_there(const slang::parsing::Token& token) const {
            return places.end(token) == behind;
        }
        bool branch_starts_there(const ExpressionSyntax& value) const {
            const auto* choice = value.as_if<ConditionalExpressionSyntax>();
            return choice && (ends_there(choice->question) || ends_there(choice->colon) ||
                              branch_starts_there(*choice->left) ||
                              branch_starts_there(*choice->right));
        }
        void handle(const BinaryExpressionSyntax& node) {
            if (is_assignment(node.kind) &&
                (ends_there(node.operatorToken) || branch_starts_there(*node.right)))
                target = node.left;
            visitDefault(node);
        }
    } visitor(*state.tree, behind);
    state.tree->root().visit(visitor);

    Assigned assigned;
    const auto selected = [&](const ElementSelectSyntax& select) {
        ++assigned.selects;
        return select.selector && select.selector->kind == SyntaxKind::BitSelect;
    };
    slang::parsing::Token name;
    for (const SyntaxNode* at = visitor.target; at && !name;) {
        if (const auto* select = at->as_if<ElementSelectExpressionSyntax>()) {
            if (!selected(*select->select))
                return std::nullopt;
            at = select->left;
        } else if (const auto* scoped = at->as_if<ScopedNameSyntax>()) {
            at = scoped->right;
        } else if (const auto* indexed = at->as_if<IdentifierSelectNameSyntax>()) {
            for (const auto* select : indexed->selectors)
                if (!selected(*select))
                    return std::nullopt;
            name = indexed->identifier;
        } else if (const auto* member = at->as_if<MemberAccessExpressionSyntax>()) {
            name = member->name;
        } else if (const auto* plain = at->as_if<IdentifierNameSyntax>()) {
            name = plain->identifier;
        } else {
            return std::nullopt;
        }
    }
    const auto offset = visitor.places.start(name);
    if (!offset)
        return std::nullopt;
    assigned.name = place_in(state.text, *offset);
    return assigned;
}

/// What stands behind the `.` or `::` the word at @p pos follows, when a value or a
/// scope does.
static std::optional<Analyzer::Members> members_before(const std::shared_ptr<const DocumentState>& state,
                                                       const Analyzer& analyzer, size_t offset) {
    const std::string& text = state->text;
    size_t behind = offset;
    backward_read_word(text, behind);
    backward_skip_ws(text, behind);
    if (behind == 0 || (text[behind - 1] != '.' &&
                        (behind < 2 || text.compare(behind - 2, 2, "::") != 0)))
        return std::nullopt;
    return analyzer.members_after(state, place_in(text, behind));
}

static lsCompletionItemKind kind_of(const Analyzer::Members::Member& member, bool after_dot) {
    using enum names::DeclKind;
    switch (member.kind) {
    case Class:
        return lsCompletionItemKind::Class;
    case Typedef:
        if (member.enumeration)
            return lsCompletionItemKind::Enum;
        [[fallthrough]];
    case ForwardTypedef:
    case TypeParameter:
        return lsCompletionItemKind::TypeParameter;
    case Subroutine:
    case Prototype:
        return after_dot ? lsCompletionItemKind::Method : lsCompletionItemKind::Function;
    case EnumMember:
        return lsCompletionItemKind::EnumMember;
    case Interface:
    case Modport:
        return lsCompletionItemKind::Interface;
    case Module:
    case Package:
    case Instance:
        return lsCompletionItemKind::Module;
    default:
        return after_dot ? lsCompletionItemKind::Field : lsCompletionItemKind::Variable;
    }
}

/// Whether @p member can stand after the dot or `::`.
static bool can_follow(const Analyzer::Members::Member& member, const Analyzer::Members& after) {
    using enum names::DeclKind;
    if (member.name == "new")
        return after.constructor;
    switch (member.kind) {
    case Formal:
        return false;
    case Class:
    case Typedef:
    case ForwardTypedef:
    case TypeParameter:
    case EnumMember:
        return after.by == names::By::Scope;
    default:
        return true;
    }
}

/// Whether a name of @p kind can be written in @p context with nothing before it.
static bool can_stand_alone(std::string_view name, names::DeclKind kind,
                            const CompletionContext& context) {
    using enum names::DeclKind;
    if (name == "new")
        return false;
    const bool event = context.kind == CompletionContextKind::EventControl;
    switch (kind) {
    case Constraint:
        return false;
    case Interface:
        if (context.after_virtual)
            return true;
        [[fallthrough]];
    case Module:
        // They start an instantiation or a declaration, and are noise in `state = |`.
        return !event && context.place != at::kStatement;
    case Package:
    case Class:
    case Typedef:
    case ForwardTypedef:
    case TypeParameter:
    case Parameter:
    case EnumMember:
    case Block:
        return !event;
    default:
        return true;
    }
}

/// Of a label at @p pos the word it stands behind, `endtask` of `endtask : name`.
static std::optional<size_t> end_word_before(const std::string& text, size_t pos) {
    static const std::unordered_set<std::string_view> labeled{
        "end",          "endchecker",   "endclass",   "endclocking",  "endfunction",
        "endgroup",     "endinterface", "endmodule",  "endpackage",   "endprimitive",
        "endprogram",   "endproperty",  "endsequence", "endtask",     "join",
        "join_any",     "join_none"};
    backward_skip_ws(text, pos);
    if (pos == 0 || text[pos - 1] != ':')
        return std::nullopt;
    backward_skip_ws(text, --pos);
    if (!labeled.contains(backward_read_word(text, pos)))
        return std::nullopt;
    return pos;
}

static CompletionContext detect_context(const DocumentState& state, int line, int col) {
    const std::string& text = state.text;
    CompletionContext ctx;
    ctx.line = line;
    ctx.col = col;

    const size_t offset = position_to_offset(text, line, col);

    // --- `include "dir/na| ------------------------------------------------
    // First: a path holds '/' and '.', which end the identifier prefix below.
    if (const auto start = include_path_start(text, offset)) {
        ctx.kind = CompletionContextKind::IncludeFile;
        ctx.prefix = text.substr(*start, offset - *start);
        const size_t limit = std::min(text.size(), offset + kIncludePathScanBytes);
        for (size_t end = offset; end < limit && text[end] != '\n'; ++end)
            if (text[end] == '"') {
                ctx.include_closing_quote =
                    lsp_column_width(std::string_view(text).substr(offset, end - offset));
                break;
            }
        return ctx;
    }

    // Step 1: read the prefix (identifier chars already typed after trigger)
    size_t pos = offset;
    ctx.prefix = backward_read_word(text, pos);
    // pos now at start of prefix
    size_t behind = pos;
    backward_skip_ws(text, behind);
    ctx.after_virtual = behind < pos && backward_read_word(text, behind) == "virtual";
    ctx.closes = end_word_before(text, pos);

    if (pos == 0) {
        ctx.kind = CompletionContextKind::Identifier;
        return ctx;
    }

    // Step 2: examine what stands immediately before the prefix.
    const char c1 = text[pos - 1];

    // --- .port | / .param | or value.member | -----------------------------
    //
    // members_before() has answered what follows a value.  Nothing but a member or a
    // named connection stands behind a dot, so without an answer there is none.
    if (c1 == '.') {
        ctx.kind = CompletionContextKind::MemberAccess;
        if (auto named = state.tree ? syntax_named_argument_context_at_dot(*state.tree, pos - 1)
                                    : std::nullopt) {
            ctx.kind = named->kind;
            ctx.scope_name = std::move(named->scope_name);
            ctx.given = std::move(named->given);
        }
        return ctx;
    }

    // --- pkg::sym | / class#(...)::sym | : likewise -----------------------
    if (pos >= 2 && text.compare(pos - 2, 2, "::") == 0) {
        ctx.kind = CompletionContextKind::PackageScope;
        return ctx;
    }

    // --- `macro_name | ----------------------------------------------------
    if (c1 == '`') {
        ctx.kind = CompletionContextKind::Macro;
        return ctx;
    }

    // --- "string | (an `include path was taken first) -----------------------
    if (c1 == '"') {
        ctx.kind = CompletionContextKind::Identifier;
        return ctx;
    }

    // --- keywords that admit only a class name ----------------------------
    //
    //   extends | / implements | -> base class
    //
    // A qualified base (`extends pkg::base_`) has already been classified as
    // PackageScope above, which is the more precise answer, so only the
    // unqualified spelling reaches here.
    {
        size_t tmp = pos;
        backward_skip_ws(text, tmp);
        const std::string kw = backward_read_word(text, tmp);
        if (kw == "extends" || kw == "implements") {
            ctx.kind = CompletionContextKind::BaseClass;
            return ctx;
        }
    }

    // --- event control @( ... | ) -----------------------------------------
    {
        const auto before = only_code(std::string_view(text).substr(0, pos));
        const size_t open = find_opening_paren(before);
        if (open < before.size() && paren_is_event_control(before, open)) {
            ctx.kind = CompletionContextKind::EventControl;
            return ctx;
        }
    }

    ctx.kind = CompletionContextKind::Identifier;
    return ctx;
}

/// What is known of a name beside how it matches.
struct Standing {
    bool expected{false};  ///< a literal of the enum that is assigned to
    bool same_type{false}; ///< has the type of what is assigned to
    int level{-1};         ///< how far out it is declared; none of a keyword or a macro
};

/// The best first: a literal of the enum that is assigned to, a value of that type, what
/// starts with what is typed, what is declared nearest, and the closest match.  A system
/// name is after all that matches as well: there are hundreds, and `$` asks for them.
static int score_of(const lsCompletionItem& item, const Standing& standing,
                    std::string_view prefix) {
    const int match = prefix_score(item.filterText ? *item.filterText : item.label, prefix);
    if (match == 0)
        return 0;
    // Each weighs more than all below it: a match is at most 100.
    return (standing.expected ? 10000 : 0) + (standing.same_type ? 5000 : 0) +
           (match >= 50 ? 2000 : 0) +
           (standing.level < 0 ? 0 : 9 - std::min(standing.level, 8)) * 150 + match -
           (item.label.starts_with('$') ? 1 : 0);
}

/// Leaves the @p limit best that match @p prefix, in order; returns whether any were left out.
static bool keep_best(std::vector<lsCompletionItem>& items,
                      const std::unordered_map<std::string, Standing>& standings,
                      std::string_view prefix, size_t limit) {
    std::vector<std::pair<int, size_t>> scored; // the index in `items`
    scored.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        const auto known = standings.find(items[i].label);
        if (const int score =
                score_of(items[i], known == standings.end() ? Standing{} : known->second, prefix))
            scored.push_back({score, i});
    }
    std::ranges::stable_sort(scored, [&](const auto& a, const auto& b) {
        return a.first != b.first ? a.first > b.first
                                  : items[a.second].label < items[b.second].label;
    });
    const bool more = scored.size() > limit;
    scored.resize(std::min(scored.size(), limit));

    std::vector<lsCompletionItem> best;
    best.reserve(scored.size());
    char number[8];
    for (const auto& [score, i] : scored) {
        std::snprintf(number, sizeof(number), "%05zu", best.size());
        items[i].sortText = optional<std::string>(number);
        best.push_back(std::move(items[i]));
    }
    items = std::move(best);
    return more;
}

static CompletionContextKind kind_behind(names::By by) {
    switch (by) {
    case names::By::Dot: return CompletionContextKind::MemberAccess;
    case names::By::Scope: return CompletionContextKind::PackageScope;
    case names::By::Call:
    case names::By::Specialization: break;
    }
    return CompletionContextKind::Argument;
}

CompletionList complete(const lsTextDocumentPositionParams& params,
                        const std::shared_ptr<const DocumentState>& snapshot,
                        const Analyzer& analyzer, const DesignConfig& design) {
    const DocumentState& state = *snapshot;
    CompletionList result;
    result.isIncomplete = false;

    const int line = params.position.line;
    const int col = params.position.character;
    const size_t offset = position_to_offset(state.text, line, col);

    auto members = members_before(snapshot, analyzer, offset);
    auto ctx = detect_context(state, line, col);
    if (members)
        ctx.kind = kind_behind(members->by);

    auto& items = result.items;
    std::unordered_map<std::string, Standing> standings;
    size_t limit = SIZE_MAX;

    switch (ctx.kind) {
    case CompletionContextKind::IncludeFile: // a path, not a symbol
        items = include_file_items(state, ctx, analyzer, design);
        return result;
    case CompletionContextKind::Identifier:
    case CompletionContextKind::EventControl: {
        // Typing a name is answered from the text-only placeholder
        // (completion_document_state()); the last parse of this buffer still
        // knows what is declared around the cursor.  Only that is read there:
        // the context was detected on the current text.  Putting the names
        // together costs a fraction of a parse, so a file that parses slowly
        // keeps the placeholder's instant answer.
        constexpr auto kPreviousParseBudget = std::chrono::milliseconds(50);
        const auto& parsed = !state.tree && state.previous_parsed && state.previous_parsed->tree &&
                                     state.previous_parsed->parse_time <= kPreviousParseBudget
                                 ? state.previous_parsed
                                 : snapshot;
        const auto offset_there = position_to_offset(parsed->text, line, col);
        const auto read = analyzer.read_at(parsed, offset_there);
        if (ctx.closes)
            if (auto name = analyzer.closed_at(read, place_in(state.text, *ctx.closes));
                !name.empty()) {
                items.push_back(make_item(std::move(name), lsCompletionItemKind::Reference));
                break;
            }
        ctx.place = place_in_tree(*read, offset_there);
        members = analyzer.visible_at(
            read, {line, col}, [&](std::string_view name, names::DeclKind kind) {
                return can_stand_alone(name, kind, ctx) && prefix_score(name, ctx.prefix) != 0;
            });
        for (const auto& member : members->members) {
            items.push_back(make_item(member.name, kind_of(member, false)));
            standings[member.name].level = member.level;
        }
        // The previous parse has the assignment too when only its value was typed since.
        size_t behind = offset;
        backward_read_word(state.text, behind);
        backward_skip_ws(state.text, behind);
        if (parsed->text.compare(0, behind, state.text, 0, behind) == 0)
            if (const auto assigned = assigned_before(*parsed, behind)) {
                std::vector<std::string_view> names;
                for (const auto& member : members->members)
                    names.push_back(member.name);
                const auto fitting =
                    analyzer.fitting(parsed, assigned->name, assigned->selects, names);
                for (const auto& value : fitting.values)
                    standings[value].same_type = true;
                for (const auto& literal : fitting.literals) {
                    standings[literal].expected = true;
                    items.push_back(make_item(literal, lsCompletionItemKind::EnumMember));
                }
            }
        for (auto& macro : current_file_macro_items_from_ast(state, true))
            items.push_back(std::move(macro));
        if (ctx.kind == CompletionContextKind::Identifier) {
            append_snippets(ctx.place, items);
            append_keywords(ctx.place, items);
            append_system_names(items);
        } else {
            append_keywords(at::kEvent, items);
        }
        limit = kMaxCompletionItems;
        break;
    }
    case CompletionContextKind::MemberAccess:
    case CompletionContextKind::PackageScope:
        if (!members)
            break;
        for (const auto& member : members->members)
            if (can_follow(member, *members))
                items.push_back(make_item(member.name, kind_of(member, ctx.kind == CompletionContextKind::MemberAccess)));
        for (const auto& method : members->methods)
            items.push_back(make_item(method, lsCompletionItemKind::Method));
        break;
    case CompletionContextKind::Argument:
        if (!members)
            break;
        for (size_t i = 0; i < members->members.size(); ++i)
            if (const auto& member = members->members[i]; !ctx.given.contains(member.name))
                items.push_back(named_item(member.name, "", members->detail(i),
                                           kind_of(member, false)));
        break;
    case CompletionContextKind::NamedPort:
    case CompletionContextKind::Parameter: {
        DesignUnits units(analyzer, snapshot);
        items = named_argument_items(units, ctx);
        break;
    }
    case CompletionContextKind::Macro:
        items = current_file_macro_items_from_ast(state, false);
        result.isIncomplete =
            append_project_macro_items(state, ctx, analyzer, kMaxCompletionItems, items);
        limit = kMaxCompletionItems;
        break;
    case CompletionContextKind::BaseClass: {
        // The one place a whole project is listed: a base class is most often in
        // another file, and nothing but a class can stand here.
        append_classes(get_dynamic_index(state), items);
        const auto open_shards = analyzer.opened_file_index_shards(params.textDocument.uri.raw_uri_);
        for (const auto& shard : *open_shards)
            if (shard.index)
                append_classes(*shard.index, items);
        if (const auto project = analyzer.project_index_snapshot())
            for (const auto& shard : project->shards)
                if (shard.index)
                    append_classes(*shard.index, items);
        break;
    }
    }

    dedupe_completion_items(items);
    result.isIncomplete |= keep_best(items, standings, ctx.prefix, limit);
    // `$` is no part of a word for every editor, and would be left before the name.
    if (ctx.prefix.starts_with('$'))
        for (auto& item : items) {
            lsTextEdit edit;
            edit.range = lsRange(lsPosition(line, col - lsp_column_width(ctx.prefix)),
                                 lsPosition(line, col));
            edit.newText = item.insertText ? *item.insertText : item.label;
            item.textEdit = optional<lsTextEdit>(std::move(edit));
        }
    // Of what is shown: a type is read from the file it is written in.
    if (members) {
        std::unordered_map<std::string_view, size_t> by_name;
        for (size_t i = 0; i < members->members.size(); ++i)
            by_name.emplace(members->members[i].name, i);
        for (auto& item : items)
            if (const auto it = by_name.find(item.label); it != by_name.end() && !item.insertText)
                item.detail = optional<std::string>(members->detail(it->second));
    }
    return result;
}
