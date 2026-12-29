#include "name_graph.hpp"

#include "lsp_position.hpp"
#include "perf_trace.hpp"
#include "syntax_index_shared.hpp"

#include <algorithm>
#include <functional>
#include <numeric>
#include <optional>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

#include <slang/diagnostics/PreprocessorDiags.h>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>

namespace names {

using namespace slang::syntax;
using slang::parsing::Token;
using slang::parsing::TokenKind;

Id Graph::find(std::string_view name) const {
    const auto it = std::ranges::lower_bound(strings, name);
    return it != strings.end() && *it == name ? Id(it - strings.begin()) : kNone;
}

std::pair<const Decl*, const Decl*> Graph::declared(Id scope, Id name) const {
    const auto found =
        std::ranges::equal_range(decls, std::pair{name, scope}, {},
                                 [](const Decl& decl) { return std::pair{decl.name, decl.scope}; });
    const auto* begin = decls.data() + (found.begin() - decls.begin());
    return {begin, begin + found.size()};
}

std::pair<const Decl*, const Decl*> Graph::declared(Id name) const {
    const auto found = std::ranges::equal_range(decls, name, {}, &Decl::name);
    const auto* begin = decls.data() + (found.begin() - decls.begin());
    return {begin, begin + found.size()};
}

std::pair<const Use*, const Use*> Graph::used(Id name) const {
    const auto found = std::ranges::equal_range(uses, name, {}, &Use::name);
    const auto* begin = uses.data() + (found.begin() - uses.begin());
    return {begin, begin + found.size()};
}

std::pair<const Import*, const Import*> Graph::imported(Id scope) const {
    const auto found = std::ranges::equal_range(imports, scope, {}, &Import::scope);
    const auto* begin = imports.data() + (found.begin() - imports.begin());
    return {begin, begin + found.size()};
}

namespace {

struct ExprHash {
    size_t operator()(const Expr& e) const {
        size_t hash = size_t(e.kind);
        for (const size_t part : {size_t(e.name), size_t(e.base), size_t(e.args)})
            hash = hash * 1000003u ^ part;
        return hash;
    }
};

struct TextHash {
    using is_transparent = void;
    size_t operator()(std::string_view text) const { return std::hash<std::string_view>{}(text); }
};

/// Takes from the graph of a whole tree what one file needs.
class Extract {
  public:
    /// @p openers: of each scope of @p whole, the file that opens it.  @p in_branch: see
    /// Opened::in_branch.
    Extract(const Graph& whole, const std::vector<uint32_t>& openers,
            std::function<bool(Id)> in_branch)
        : whole_(whole), openers_(openers), in_branch_(std::move(in_branch)),
          strings_(whole.strings.size()), exprs_(whole.exprs.size()), scopes_(whole.scopes.size()),
          above_(whole.scopes.size()) {}

    /// @p part has entries of the whole graph, whose ids it uses, and is of the file
    /// @p home.  What that writes stands in the scope @p around; another that it does not
    /// open is Elsewhere.  @p kept are scopes that it opens and that others have to find,
    /// kept when nothing of it is in them.
    Graph operator()(Graph part, uint32_t home, Id around, const std::vector<Id>& kept) {
        ++turn_;
        out_ = {};
        home_ = home;
        around_ = around;
        out_.scopes.push_back({});
        for (auto id = around; id != kNone; id = whole_.scopes[id].parent)
            above_[id] = turn_;
        scopes_[around] = {turn_, 0};
        for (auto& decl : part.decls) {
            decl.scope = scope(decl.scope);
            decl.inner = scope(decl.inner);
            decl.type = expr(decl.type);
            decl.keys = expr(decl.keys);
        }
        for (auto& use : part.uses) {
            use.scope = scope(use.scope);
            use.qualifier = expr(use.qualifier);
        }
        for (auto& import : part.imports)
            import.scope = scope(import.scope);
        for (auto& each : part.specialized) {
            each.scope = scope(each.scope);
            each.expr = expr(each.expr);
        }
        for (auto& each : part.includes)
            each.scope = scope(each.scope);
        for (const auto id : kept)
            scope(id);
        part.scopes = std::move(out_.scopes);
        part.exprs = std::move(out_.exprs);
        part.goes_on = std::move(out_.goes_on);
        sort(part);
        return part;
    }

  private:
    struct Mapped {
        uint32_t turn{0};
        Id id{kNone};
    };

    Id scope(Id id) {
        if (id == kNone)
            return kNone;
        if (scopes_[id].turn == turn_)
            return scopes_[id].id;
        auto each = whole_.scopes[id];
        const bool elsewhere = openers_[id] != home_;
        // What is around `around`, only the file that has the `include` knows.
        const bool outer = elsewhere && each.parent != kNone && each.parent != around_ &&
                           above_[each.parent] == turn_;
        each.parent = outer ? kNone : scope(each.parent);
        const auto to = Id(out_.scopes.size());
        scopes_[id] = {turn_, to};
        if (elsewhere) {
            out_.scopes.push_back({ScopeKind::Elsewhere, each.name, each.parent});
            out_.goes_on.push_back({openers_[id], to, in_branch_(id)});
            return to;
        }
        out_.scopes.push_back(each);
        const auto base = expr(each.base), implements = expr(each.implements);
        out_.scopes[to].base = base;
        out_.scopes[to].implements = implements;
        return to;
    }
    Id expr(Id id) {
        if (id == kNone)
            return kNone;
        if (exprs_[id].turn == turn_)
            return exprs_[id].id;
        auto each = whole_.exprs[id];
        each.base = each.kind == ExprKind::Scope ? scope(each.base) : expr(each.base);
        each.args = expr(each.args);
        exprs_[id] = {turn_, Id(out_.exprs.size())};
        out_.exprs.push_back(each);
        return exprs_[id].id;
    }

    /// Names in order, so that finding one is a search and two builds are equal.
    void sort(Graph& part) {
        std::vector<Id> kept;
        const auto each_name = [&](const auto& visit) {
            for (auto& scope : part.scopes)
                visit(scope.name);
            for (auto& expr : part.exprs)
                visit(expr.name);
            for (auto& decl : part.decls) {
                visit(decl.name);
                visit(decl.macro);
            }
            for (auto& use : part.uses) {
                visit(use.name);
                visit(use.macro);
            }
            for (auto& import : part.imports) {
                visit(import.package);
                visit(import.item);
            }
            for (auto& include : part.includes)
                visit(include.leaves);
            visit(part.leaves);
        };
        each_name([&](Id& name) {
            if (name != kNone && strings_[name].turn != turn_) {
                strings_[name].turn = turn_;
                kept.push_back(name);
            }
        });
        std::ranges::sort(kept, {},
                          [&](Id id) -> const std::string& { return whole_.strings[id]; });
        part.strings.reserve(kept.size());
        for (const auto id : kept) {
            strings_[id].id = Id(part.strings.size());
            part.strings.push_back(whole_.strings[id]);
        }
        each_name([&](Id& name) {
            if (name != kNone)
                name = strings_[name].id;
        });
        std::ranges::stable_sort(part.decls, {}, [](const Decl& decl) {
            return std::tuple{decl.name, decl.scope, decl.line, decl.col};
        });
        std::ranges::stable_sort(
            part.uses, {}, [](const Use& use) { return std::tuple{use.name, use.line, use.col}; });
        std::ranges::stable_sort(part.imports, {}, &Import::scope);
    }

    const Graph& whole_;
    const std::vector<uint32_t>& openers_;
    std::function<bool(Id)> in_branch_;
    std::vector<Mapped> strings_, exprs_, scopes_;
    std::vector<uint32_t> above_; ///< the turn in which a scope is `around` or outside of it
    uint32_t turn_{0}, home_{0};
    Id around_{kNone};
    Graph out_;
};

struct Builder : SyntaxVisitor<Builder> {
    const slang::SourceManager& sm;
    SyntaxIndex index; ///< for its table of files alone
    SourceFileIdResolver files;
    Graph graph;
    std::unordered_map<std::string, Id, TextHash, std::equal_to<>> string_ids;
    std::unordered_map<Expr, Id, ExprHash> expr_ids;
    /// Identifier tokens some rule has dealt with.
    std::unordered_set<uint64_t> done;
    Id scope{0};
    /// The file that has each entry of the graph's tables.
    struct Homes {
        std::vector<uint32_t> scopes, decls, uses, imports, specialized;
    } homes;
    /// What each scope covers of its file's text: where an `include in it is.
    /// Of each scope but the unit, the first of which is scope 1.
    struct Extent {
        slang::SourceLocation start, end;
        bool ended{true}; ///< by a token that is there
    };
    std::vector<Extent> extents;

    explicit Builder(const slang::SourceManager& sm) : sm(sm) {
        graph.scopes.push_back({});
        homes.scopes.push_back(kNone);
    }

    // --- tables ---------------------------------------------------------------

    Id string(std::string_view text) {
        if (const auto it = string_ids.find(text); it != string_ids.end())
            return it->second;
        const auto id = Id(graph.strings.size());
        graph.strings.emplace_back(text);
        string_ids.emplace(std::string(text), id);
        return id;
    }
    Id expr(ExprKind kind, Id name = kNone, Id base = kNone, Id args = kNone) {
        const Expr node{kind, name, base, args};
        const auto [it, added] = expr_ids.try_emplace(node, Id(graph.exprs.size()));
        if (added)
            graph.exprs.push_back(node);
        return it->second;
    }

    static uint64_t key(const Token& token) {
        return (uint64_t(token.location().buffer().getId()) << 32) | token.location().offset();
    }
    /// Of each part of a token that a macro put together, that token; and the
    /// name such a token is.
    std::set<slang::parsing::PreprocessorMetadata::Pasted> pasted;
    std::set<slang::SourceLocation> wholes;
    std::map<slang::SourceLocation, std::string> whole_names;
    /// Where what a macro put together as @p token stands, if it did.
    std::optional<slang::SourceLocation> whole_of(const Token& token) const {
        for (auto at = token.location();; at = sm.getOriginalLoc(at)) {
            if (wholes.contains(at))
                return at;
            if (!sm.isMacroArgLoc(at))
                return std::nullopt;
        }
    }

    static bool is_name(const Token& token) {
        return token && token.kind == TokenKind::Identifier && token.location().valid() &&
               !token.valueText().empty();
    }
    /// The macro whose own text writes @p token: that of `a` too, which gives it
    /// on, in `define M `N(a).
    Id macro_writing(const Token& token) {
        if (const auto whole = whole_of(token)) { // `a``_b` has the place of the argument
            whole_names.try_emplace(*whole, token.valueText());
            return string(sm.getMacroName(*whole));
        }
        auto at = token.location(), argument = at;
        while (sm.isMacroArgLoc(at)) {
            argument = at;
            at = sm.getOriginalLoc(at);
        }
        if (sm.isMacroLoc(at))
            return string(sm.getMacroName(at));
        // `define M(A = f()): what the call leaves out is not written there.
        if (argument != at && !written_at_call(argument, at))
            return string(sm.getMacroName(argument));
        return kNone;
    }
    /// Whether @p at, where the text of the macro argument @p argument is, is in
    /// the call as the file has it.
    bool written_at_call(slang::SourceLocation argument, slang::SourceLocation at) const {
        slang::SourceRange call{argument, argument};
        while (sm.isMacroLoc(call.start()))
            call = sm.getExpansionRange(call.start());
        return at.buffer() == call.start().buffer() && call.start() <= at && at < call.end();
    }
    uint32_t home(const Token& token) { return files.for_token(index, sm, token); }

    void use(const Token& token, Role role, Id qualifier = kNone, Form form = Form::Plain,
             Id in_scope = kNone) {
        if (!is_name(token))
            return;
        done.insert(key(token));
        Use each;
        each.name = string(token.valueText());
        each.scope = in_scope == kNone ? scope : in_scope;
        each.qualifier = qualifier;
        each.role = role;
        each.form = form;
        each.macro = macro_writing(token);
        each.made = whole_of(token).has_value();
        add(each, token);
    }
    void add(Use& each, const Token& token) {
        // An argument is where it is typed; a macro's own text at the call.
        const auto at = each.macro == kNone ? sm.getFullyOriginalLoc(token.location())
                                            : sm.getFullyExpandedLoc(token.location());
        each.line = int(sm.getFileLineNumber(at));
        each.col = lsp_column(sm, at);
        if (role_in_call(each))
            if (const auto call = call_at(at); call != kNone) {
                each.role = Role::Given;
                given.emplace_back(graph.uses.size(), call);
            }
        graph.uses.push_back(each);
        homes.uses.push_back(home(token));
    }
    /// `a.` or `a::`, up to @p separator, with nothing behind it.
    void unwritten(const Token& separator, ExprKind kind, Id left) {
        if (!separator || separator.isMissing() || !separator.location().valid())
            return;
        Use each;
        each.scope = scope;
        each.qualifier = expr(kind, kNone, left);
        each.role = Role::Unwritten;
        each.macro = macro_writing(separator);
        add(each, separator);
        graph.uses.back().col += int(separator.rawText().size());
    }
    /// The same when @p name, the token the parser found next, is not typed right
    /// behind it: it stands on another line, past a directive, or a macro writes it.
    void behind(const Token& separator, const Token& name, ExprKind kind, Id left) {
        if (!name || !is_name(name) || !name.trivia().empty() ||
            macro_writing(name) != macro_writing(separator))
            unwritten(separator, kind, left);
    }
    static bool role_in_call(const Use& use) {
        return (use.role == Role::Plain || use.role == Role::Path) && use.macro == kNone;
    }

    /// See build(): by where they start; what is given to each; uses in them.
    std::vector<CallText> calls;
    std::unordered_map<Id, Id> given_to;
    std::vector<std::pair<size_t, Id>> given;
    Id call_at(slang::SourceLocation at) const {
        if (calls.empty() || sm.isIncludedFileLoc(at))
            return kNone;
        const auto it = std::ranges::upper_bound(calls, at.offset(), {}, &CallText::start);
        return it != calls.begin() && at.offset() < std::prev(it)->end
                   ? Id(std::prev(it) - calls.begin())
                   : kNone;
    }
    void give() {
        for (const auto& [use, call] : given)
            if (const auto it = given_to.find(call); it != given_to.end())
                graph.uses[use].qualifier = it->second;
    }
    /// A declaration no token names, at @p token.
    Decl& imply(std::string_view name, DeclKind kind, const Token& token) {
        Decl decl;
        decl.kind = kind;
        decl.name = string(name);
        decl.scope = scope;
        decl.macro = decl.name;
        decl.file = files.for_declaration_token(index, sm, token);
        std::tie(decl.line, decl.col) = token_pos_line1_col0(sm, token);
        graph.decls.push_back(decl);
        homes.decls.push_back(home(token));
        return graph.decls.back();
    }

    Decl* declare(const Token& token, DeclKind kind, Id type = kNone, size_t dims = 0,
                  Id inner = kNone) {
        if (!is_name(token))
            return nullptr;
        done.insert(key(token));
        Decl decl;
        decl.kind = kind;
        decl.name = string(token.valueText());
        decl.scope = scope;
        decl.type = type;
        decl.inner = inner;
        decl.dims = uint8_t(std::min<size_t>(dims, 255));
        if (kind == DeclKind::Formal)
            decl.place = formals_of[scope]++;
        decl.macro = macro_writing(token);
        decl.made = whole_of(token).has_value();
        if (decl.macro != kNone) {
            const auto call = sm.getFullyExpandedLoc(token.location());
            decl.call_line = int(sm.getFileLineNumber(call));
            decl.call_col = lsp_column(sm, call);
        }
        decl.file = files.for_declaration_token(index, sm, token);
        std::tie(decl.line, decl.col) = token_pos_line1_col0(sm, token);
        graph.decls.push_back(decl);
        homes.decls.push_back(home(token));
        return &graph.decls.back();
    }

    Id open(ScopeKind kind, const Token& name, const SyntaxNode& node, Id base = kNone) {
        Scope each;
        each.kind = kind;
        each.parent = scope;
        each.base = base;
        if (is_name(name)) {
            each.name = string(name.valueText());
        } else {
            const auto at = sm.getFullyExpandedLoc(node.getFirstToken().location());
            each.name = string("#" + std::to_string(sm.getFileLineNumber(at)) + ":" +
                               std::to_string(node.getFirstToken().location().offset()));
        }
        graph.scopes.push_back(each);
        homes.scopes.push_back(home(node.getFirstToken()));
        const auto id = Id(graph.scopes.size() - 1);
        extents.push_back({sm.getFullyExpandedLoc(node.getFirstToken().location()),
                           sm.getFullyExpandedLoc(node.getLastToken().location()),
                           !node.getLastToken().isMissing()});
        return id;
    }
    template <typename F> void inside(Id id, F&& f) {
        const auto outer = std::exchange(scope, id);
        f();
        scope = outer;
    }
    void end_label(const NamedBlockClauseSyntax* label) {
        if (label)
            use(label->name, Role::EndLabel);
    }

    /// What an attribute is given is read, whatever it stands before.
    template <typename T> void visit(const T& node) {
        if constexpr (requires {
                          node.attributes.begin();
                          (*this).handle(node);
                      })
            walk_all(node.attributes);
        SyntaxVisitor<Builder>::visit(node);
    }
    template <typename T> void walk(const T* node) {
        if (node)
            node->visit(*this);
    }
    template <typename T> void walk_all(const T& list) {
        for (const auto* each : list)
            walk(each);
    }

    // --- expressions as receivers and types -------------------------------------

    Id value(const SyntaxNode* node) {
        if (!node)
            return expr(ExprKind::Other);
        if (const auto* name = node->as_if<IdentifierNameSyntax>())
            return expr(ExprKind::Name, string(name->identifier.valueText()));
        if (const auto* name = node->as_if<IdentifierSelectNameSyntax>())
            return selected(expr(ExprKind::Name, string(name->identifier.valueText())),
                            name->selectors);
        if (const auto* name = node->as_if<ClassNameSyntax>())
            return expr(ExprKind::Specialize, kNone,
                        expr(ExprKind::Name, string(name->identifier.valueText())),
                        arguments(name->parameters));
        if (const auto* name = node->as_if<KeywordNameSyntax>())
            return keyword(name->keyword);
        if (const auto* name = node->as_if<ScopedNameSyntax>())
            return scoped(*name);
        if (const auto* access = node->as_if<MemberAccessExpressionSyntax>())
            return expr(ExprKind::Member, string(access->name.valueText()), value(access->left));
        if (const auto* select = node->as_if<ElementSelectExpressionSyntax>())
            return is_range(select->select) ? value(select->left)
                                            : expr(ExprKind::Select, kNone, value(select->left));
        if (const auto* call = node->as_if<InvocationExpressionSyntax>())
            return expr(ExprKind::Call, kNone, value(call->left));
        if (const auto* call = node->as_if<ArrayOrRandomizeMethodExpressionSyntax>()) {
            const auto method = value(call->method);
            return graph.exprs[method].kind == ExprKind::Call ? method
                                                              : expr(ExprKind::Call, kNone, method);
        }
        if (const auto* cast = node->as_if<CastExpressionSyntax>())
            return expr(ExprKind::Object, kNone, type(cast->left));
        if (const auto* inner = node->as_if<ParenthesizedExpressionSyntax>())
            return value(inner->expression);
        if (const auto* typed = node->as_if<DataTypeSyntax>())
            return expr(ExprKind::Object, kNone, type(typed));
        if (node->as_if<LiteralExpressionSyntax>())
            return expr(ExprKind::Builtin);
        return expr(ExprKind::Other);
    }
    Id keyword(const Token& token) {
        switch (token.kind) {
        case TokenKind::ThisKeyword:
            return expr(ExprKind::This);
        case TokenKind::SuperKeyword:
            return expr(ExprKind::Super);
        case TokenKind::UnitSystemName:
            return expr(ExprKind::Unit);
        case TokenKind::RootSystemName:
            return expr(ExprKind::Root);
        case TokenKind::LocalKeyword:
            return expr(ExprKind::Local);
        case TokenKind::NewKeyword:
            return expr(ExprKind::Name, string("new"));
        default:
            return expr(ExprKind::Name, string(token.valueText()));
        }
    }
    static bool is_range(const ElementSelectSyntax* select) {
        return select && select->selector && select->selector->as_if<RangeSelectSyntax>();
    }
    Id selected(Id base, const SyntaxList<ElementSelectSyntax>& selectors) {
        for (const auto* each : selectors)
            if (!is_range(each))
                base = expr(ExprKind::Select, kNone, base);
        return base;
    }
    Id scoped(const ScopedNameSyntax& name) {
        const auto left = value(name.left);
        const auto kind =
            name.separator.kind == TokenKind::DoubleColon ? ExprKind::Scoped : ExprKind::Member;
        const auto of = [&](const Token& token) {
            return expr(kind, string(token.valueText()), left);
        };
        if (const auto* right = name.right->as_if<IdentifierNameSyntax>())
            return of(right->identifier);
        if (const auto* right = name.right->as_if<IdentifierSelectNameSyntax>())
            return selected(of(right->identifier), right->selectors);
        if (const auto* right = name.right->as_if<ClassNameSyntax>())
            return expr(ExprKind::Specialize, kNone, of(right->identifier),
                        arguments(right->parameters));
        if (const auto* right = name.right->as_if<KeywordNameSyntax>())
            return right->keyword.kind == TokenKind::ThisKeyword &&
                           graph.exprs[left].kind == ExprKind::Local
                       ? expr(ExprKind::This, kNone, left)
                   : right->keyword.kind == TokenKind::ThisKeyword ||
                           right->keyword.kind == TokenKind::SuperKeyword
                       ? keyword(right->keyword)
                       : of(right->keyword);
        return expr(ExprKind::Other);
    }
    /// `C #(...)`, met where the names of its arguments are looked up.
    void specialized(Id id, const Token& token) {
        graph.specialized.push_back({id, scope});
        homes.specialized.push_back(home(token));
    }
    Id arguments(const ParameterValueAssignmentSyntax* parameters) {
        std::vector<std::pair<Id, Id>> each;
        if (parameters)
            for (const auto* parameter : parameters->parameters) {
                if (const auto* named = parameter->as_if<NamedParamAssignmentSyntax>())
                    each.emplace_back(string(named->name.valueText()), type(named->expr));
                else if (const auto* ordered = parameter->as_if<OrderedParamAssignmentSyntax>())
                    each.emplace_back(kNone, type(ordered->expr));
            }
        Id chain = kNone;
        for (const auto& [name, of] : std::views::reverse(each))
            chain = expr(ExprKind::Arg, name, of, chain);
        return chain;
    }

    /// What @p node names as a type.
    Id type(const SyntaxNode* node) {
        if (!node)
            return expr(ExprKind::Builtin);
        if (const auto* named = node->as_if<NamedTypeSyntax>())
            return type(named->name);
        if (const auto* name = node->as_if<IdentifierNameSyntax>())
            return expr(ExprKind::TypeName, string(name->identifier.valueText()));
        if (const auto* name = node->as_if<IdentifierSelectNameSyntax>())
            return expr(ExprKind::TypeName, string(name->identifier.valueText()));
        if (const auto* name = node->as_if<ClassNameSyntax>())
            return expr(ExprKind::Specialize, kNone,
                        expr(ExprKind::TypeName, string(name->identifier.valueText())),
                        arguments(name->parameters));
        if (const auto* name = node->as_if<ScopedNameSyntax>()) {
            // `ifc.master p`: the interface.
            if (name->separator.kind == TokenKind::Dot)
                return type(name->left);
            return scoped(*name);
        }
        if (const auto* virtual_type = node->as_if<VirtualInterfaceTypeSyntax>()) {
            const auto of = expr(ExprKind::TypeName, string(virtual_type->name.valueText()));
            return through(virtual_type->modport, virtual_type->parameters
                                                      ? expr(ExprKind::Specialize, kNone, of,
                                                             arguments(virtual_type->parameters))
                                                      : of);
        }
        if (const auto* aggregate = node->as_if<StructUnionTypeSyntax>()) {
            const auto it = structs.find(aggregate);
            return it == structs.end() ? expr(ExprKind::Other)
                                       : expr(ExprKind::Scope, kNone, it->second);
        }
        if (const auto* reference = node->as_if<TypeReferenceSyntax>())
            return expr(ExprKind::TypeOf, kNone, value(reference->expr));
        if (const auto* text = node->as_if<KeywordTypeSyntax>())
            return expr(ExprKind::Builtin, string(text->keyword.valueText()));
        if (node->as_if<DataTypeSyntax>() || node->as_if<LiteralExpressionSyntax>())
            return expr(ExprKind::Builtin);
        return expr(ExprKind::Other);
    }
    std::unordered_map<const StructUnionTypeSyntax*, Id> structs;

    /// Packed dimensions that select within @p type before its own members show.
    static size_t packed_dims(const DataTypeSyntax* type) {
        if (const auto* aggregate = type ? type->as_if<StructUnionTypeSyntax>() : nullptr)
            return aggregate->dimensions.size();
        if (const auto* named = type ? type->as_if<NamedTypeSyntax>() : nullptr)
            if (const auto* name = named->name->as_if<IdentifierSelectNameSyntax>())
                return name->selectors.size();
        if (const auto* named = type ? type->as_if<NamedTypeSyntax>() : nullptr)
            if (const auto* name = named->name->as_if<ScopedNameSyntax>())
                if (const auto* right = name->right->as_if<IdentifierSelectNameSyntax>())
                    return right->selectors.size();
        return 0;
    }

    /// The type each dimension is indexed by, if any names one: after the
    /// unpacked ones come @p packed that are not.
    Id keys(const SyntaxList<VariableDimensionSyntax>& dimensions, size_t packed) {
        std::vector<Id> each;
        bool any = false;
        for (const auto* dimension : dimensions) {
            const auto* range = dimension->specifier
                                    ? dimension->specifier->as_if<RangeDimensionSpecifierSyntax>()
                                    : nullptr;
            const auto* select = range ? range->selector->as_if<BitSelectSyntax>() : nullptr;
            const auto of = select ? type(select->expr) : kNone;
            const auto kind = of == kNone ? ExprKind::Other : graph.exprs[of].kind;
            const bool named = kind == ExprKind::TypeName || kind == ExprKind::Scoped ||
                               kind == ExprKind::Specialize;
            any |= named;
            each.push_back(named ? of : kNone);
        }
        if (!any)
            return kNone;
        each.resize(each.size() + packed, kNone);
        Id chain = kNone;
        for (const auto of : std::views::reverse(each))
            chain = expr(ExprKind::Arg, kNone, of, chain);
        return chain;
    }

    /// Visits @p node, a type, and says what it is.
    Id typed(const DataTypeSyntax* node) {
        walk(node);
        return type(node);
    }

    // --- names --------------------------------------------------------------------

    void handle(const IdentifierNameSyntax& node) { use(node.identifier, Role::Plain); }
    void handle(const IdentifierSelectNameSyntax& node) {
        use(node.identifier, Role::Plain);
        walk_all(node.selectors);
    }
    void handle(const ClassNameSyntax& node) {
        use(node.identifier, Role::Type);
        specialized(type(&node), node.identifier);
        named_parameters(node.parameters,
                         expr(ExprKind::TypeName, string(node.identifier.valueText())));
    }
    void handle(const KeywordNameSyntax&) {}
    void handle(const SystemNameSyntax&) {}
    void handle(const NamedTypeSyntax& node) { type_name(*node.name); }
    void type_name(const NameSyntax& node) {
        if (const auto* name = node.as_if<IdentifierNameSyntax>())
            use(name->identifier, Role::Type);
        else if (const auto* select = node.as_if<IdentifierSelectNameSyntax>()) {
            use(select->identifier, Role::Type);
            walk_all(select->selectors);
        } else
            node.visit(*this);
    }
    void handle(const ScopedNameSyntax& node) {
        const bool scope_operator = node.separator.kind == TokenKind::DoubleColon;
        const auto left = value(node.left);
        if (const auto* name = node.left->as_if<IdentifierNameSyntax>(); name && scope_operator)
            use(name->identifier, Role::Type);
        else if (scope_operator)
            walk(node.left.get());
        else
            head(*node.left);
        const auto role = scope_operator ? Role::Scoped : Role::Member;
        behind(node.separator, node.right->getFirstToken(),
               scope_operator ? ExprKind::Scoped : ExprKind::Member, left);
        if (const auto* right = node.right->as_if<IdentifierNameSyntax>()) {
            use(right->identifier, role, left);
        } else if (const auto* select = node.right->as_if<IdentifierSelectNameSyntax>()) {
            use(select->identifier, role, left);
            walk_all(select->selectors);
        } else if (const auto* cls = node.right->as_if<ClassNameSyntax>()) {
            use(cls->identifier, role, left);
            specialized(value(&node), cls->identifier);
            named_parameters(cls->parameters,
                             expr(scope_operator ? ExprKind::Scoped : ExprKind::Member,
                                  string(cls->identifier.valueText()), left));
        }
    }
    /// What stands before a dot.
    void head(const SyntaxNode& node) {
        if (const auto* name = node.as_if<IdentifierNameSyntax>()) {
            use(name->identifier, Role::Path);
        } else if (const auto* select = node.as_if<IdentifierSelectNameSyntax>()) {
            use(select->identifier, Role::Path);
            walk_all(select->selectors);
        } else {
            node.visit(*this);
        }
    }
    void handle(const MemberAccessExpressionSyntax& node) {
        head(*node.left);
        const auto left = value(node.left);
        behind(node.dot, node.name, ExprKind::Member, left);
        use(node.name, Role::Member, left);
    }
    /// The type of an interface @p of seen through @p modport.
    Id through(const DotMemberClauseSyntax* modport, Id of) {
        if (!modport || !is_name(modport->member))
            return of;
        return expr(ExprKind::TypeOf, kNone,
                    expr(ExprKind::Member, string(modport->member.valueText()),
                         expr(ExprKind::Object, kNone, of)));
    }
    void handle(const VirtualInterfaceTypeSyntax& node) {
        use(node.name, Role::Type);
        const auto of = expr(ExprKind::TypeName, string(node.name.valueText()));
        named_parameters(node.parameters, of);
        if (node.modport)
            use(node.modport->member, Role::Member, expr(ExprKind::Object, kNone, of));
    }
    void named_parameters(const ParameterValueAssignmentSyntax* node, Id of) {
        if (!node)
            return;
        for (const auto* each : node->parameters) {
            if (const auto* named = each->as_if<NamedParamAssignmentSyntax>()) {
                use(named->name, Role::Parameter, of);
                walk(named->expr);
            } else
                walk(each);
        }
    }

    // --- calls ----------------------------------------------------------------------

    void call_arguments(const ArgumentListSyntax* node, Id callee) {
        if (!node)
            return;
        size_t place = 0;
        for (const auto* each : node->parameters) {
            const auto* named = each->as_if<NamedArgumentSyntax>();
            if (named)
                use(named->name, Role::Argument, callee);
            const auto* given = named ? bare(named->expr) : bare(each);
            if (given && given->as_if<AssignmentPatternExpressionSyntax>())
                assigned(given, expr(ExprKind::Formal,
                                     string(named ? std::string(named->name.valueText())
                                                  : "#" + std::to_string(place)),
                                     callee));
            else if (named)
                walk(named->expr);
            else
                walk(each);
            ++place;
        }
    }
    /// The expression an argument is, or null.
    static const SyntaxNode* bare(const SyntaxNode* node) {
        if (const auto* ordered = node ? node->as_if<OrderedArgumentSyntax>() : nullptr)
            node = ordered->expr;
        if (const auto* property = node ? node->as_if<SimplePropertyExprSyntax>() : nullptr)
            if (const auto* sequence = property->expr->as_if<SimpleSequenceExprSyntax>();
                sequence && !sequence->repetition)
                return sequence->expr;
        return nullptr;
    }
    void handle(const InvocationExpressionSyntax& node) {
        walk(node.left.get());
        const auto callee = value(node.left);
        if (graph.exprs[callee].name != kNone && graph.text(graph.exprs[callee].name) == "new")
            constructor(node.left->getLastToken(), callee);
        call_arguments(node.arguments, callee);
        if (calls.empty() || !node.arguments)
            return;
        const auto at = sm.getFullyOriginalLoc(node.left->getFirstToken().location());
        const auto call = call_at(at);
        if (call == kNone || calls[call].start != at.offset())
            return;
        Id chain = kNone;
        for (const auto* each : node.arguments->parameters)
            if (const auto* argument = bare(each))
                if (const auto of = value(argument); graph.exprs[of].kind != ExprKind::Other &&
                                                     graph.exprs[of].kind != ExprKind::Builtin)
                    chain = expr(ExprKind::Arg, kNone, of, chain);
        given_to[call] = chain;
    }
    void constructor(const Token& token, Id callee) {
        if (token.kind != TokenKind::NewKeyword || token.isMissing())
            return;
        Use each;
        each.name = string("new");
        each.scope = scope;
        each.qualifier = callee;
        each.role = Role::New;
        each.macro = macro_writing(token);
        add(each, token);
    }
    /// The object an unqualified `new` makes, while its assignment is visited.
    Id made{kNone};
    void handle(const NewClassExpressionSyntax& node) {
        auto callee = value(node.scopedNew);
        if (node.scopedNew->as_if<KeywordNameSyntax>())
            callee =
                made == kNone ? expr(ExprKind::Other) : expr(ExprKind::Member, string("new"), made);
        const auto outer = std::exchange(made, kNone);
        constructor(node.scopedNew->getLastToken(), callee);
        walk(node.scopedNew.get());
        call_arguments(node.argList, callee);
        made = outer;
    }
    /// The value a pattern without a type fills, while its assignment is visited.
    Id filled{kNone};
    void assigned(const SyntaxNode* node, Id object) {
        while (const auto* inner = node ? node->as_if<ParenthesizedExpressionSyntax>() : nullptr)
            node = inner->expression;
        if (!node)
            return;
        const auto outer_made =
            std::exchange(made, node->as_if<NewClassExpressionSyntax>() ? object : kNone);
        const auto outer_filled = std::exchange(
            filled, node->as_if<AssignmentPatternExpressionSyntax>() ? object : kNone);
        node->visit(*this);
        made = outer_made;
        filled = outer_filled;
    }
    /// The function a `return` returns from, by its name: what `f = x` assigns to.
    Id returned{kNone};
    void handle(const ReturnStatementSyntax& node) {
        if (returned == kNone)
            walk(node.returnValue);
        else
            assigned(node.returnValue, returned);
    }
    void handle(const BinaryExpressionSyntax& node) {
        walk(node.left.get());
        if (node.kind == SyntaxKind::AssignmentExpression ||
            node.kind == SyntaxKind::NonblockingAssignmentExpression ||
            node.kind == SyntaxKind::EqualityExpression ||
            node.kind == SyntaxKind::InequalityExpression)
            assigned(node.right.get(), value(node.left));
        else
            walk(node.right.get());
    }
    void handle(const AssignmentPatternExpressionSyntax& node) {
        const auto of = node.type ? expr(ExprKind::Object, kNone, typed(node.type)) : filled;
        const auto outer = std::exchange(filled, kNone);
        if (const auto* items = node.pattern->as_if<StructuredAssignmentPatternSyntax>()) {
            for (const auto* item : items->items) {
                const auto* name = item->key->as_if<IdentifierNameSyntax>();
                if (name)
                    use(name->identifier, Role::PatternKey, of);
                else
                    walk(item->key.get());
                assigned(item->expr.get(),
                         of == kNone ? kNone
                         : name ? expr(ExprKind::Member, string(name->identifier.valueText()), of)
                                : expr(ExprKind::Select, kNone, of));
            }
        } else if (const auto* items = node.pattern->as_if<SimpleAssignmentPatternSyntax>()) {
            for (const auto* item : items->items)
                assigned(item, of == kNone ? kNone : expr(ExprKind::Select, kNone, of));
        } else {
            walk(node.pattern.get());
        }
        filled = outer;
    }
    void handle(const NamedStructurePatternMemberSyntax& node) {
        use(node.name, Role::PatternKey);
        walk(node.pattern.get());
    }
    void handle(const VariablePatternSyntax& node) {
        declare(node.variableName, DeclKind::Local, expr(ExprKind::Other));
    }
    void handle(const WildcardPatternSyntax& node) { wildcard(node.star); }
    void handle(const WildcardPortListSyntax& node) { wildcard(node.star); }
    void handle(const WildcardUdpPortListSyntax& node) { wildcard(node.star); }
    void handle(const TaggedPatternSyntax& node) {
        use(node.memberName, Role::PatternKey);
        walk(node.pattern);
    }
    void handle(const TaggedUnionExpressionSyntax& node) {
        use(node.member, Role::PatternKey, filled);
        walk(node.expr);
    }

    /// `randomize() with {...}`, `q.find(x) with (...)`.
    void handle(const ArrayOrRandomizeMethodExpressionSyntax& node) {
        const auto* call = node.method->as_if<InvocationExpressionSyntax>();
        const auto* callee = call ? call->left.get() : node.method.get();
        std::string_view method;
        Id receiver = kNone;
        if (const auto* name = callee->as_if<ScopedNameSyntax>()) {
            if (const auto* right = name->right->as_if<IdentifierNameSyntax>())
                method = right->identifier.valueText();
            receiver = value(name->left);
        } else if (const auto* access = callee->as_if<MemberAccessExpressionSyntax>()) {
            method = access->name.valueText();
            receiver = value(access->left);
        } else if (const auto* plain = callee->as_if<IdentifierNameSyntax>()) {
            method = plain->identifier.valueText();
        }
        if (method == "randomize" || node.constraints) {
            walk(node.method.get());
            const bool of_std = receiver != kNone && graph.exprs[receiver].kind == ExprKind::Name &&
                                graph.strings[graph.exprs[receiver].name] == "std";
            const auto with = of_std ? scope
                                     : open(ScopeKind::With, {}, node,
                                            receiver == kNone ? expr(ExprKind::This) : receiver);
            inside(with, [&] {
                walk(node.args);
                walk(node.constraints);
            });
            return;
        }
        walk(callee);
        const auto with = open(ScopeKind::Block, {}, node);
        inside(with, [&] {
            const auto element =
                expr(ExprKind::Select, kNone, receiver == kNone ? expr(ExprKind::Other) : receiver);
            const auto of = expr(ExprKind::TypeOf, kNone, element);
            const IdentifierNameSyntax* iterator = nullptr;
            if (call && call->arguments)
                for (const auto* argument : call->arguments->parameters)
                    if (const auto* ordered = argument->as_if<OrderedArgumentSyntax>()) {
                        const SyntaxNode* inner = ordered->expr;
                        if (const auto* property = inner->as_if<SimplePropertyExprSyntax>())
                            inner = property->expr;
                        if (const auto* sequence = inner->as_if<SimpleSequenceExprSyntax>())
                            inner = sequence->expr;
                        if (inner && !iterator)
                            iterator = inner->as_if<IdentifierNameSyntax>();
                    }
            if (iterator) {
                declare(iterator->identifier, DeclKind::Iterator, of);
            } else {
                imply("item", DeclKind::Iterator, node.getFirstToken()).type = of;
            }
            walk(node.args);
        });
    }

    // --- declarations ---------------------------------------------------------------

    bool in_procedure() const {
        for (auto id = scope; id != kNone; id = graph.scopes[id].parent)
            switch (graph.scopes[id].kind) {
            case ScopeKind::Block:
            case ScopeKind::Subroutine:
                return true;
            case ScopeKind::Struct:
                continue;
            default:
                return false;
            }
        return false;
    }
    void declarators(const SeparatedSyntaxList<DeclaratorSyntax>& list, const DataTypeSyntax* node,
                     DeclKind kind) {
        const auto of = typed(node);
        for (const auto* each : list)
            declarator(*each, of, packed_dims(node), kind);
    }
    void declarator(const DeclaratorSyntax& node, Id of, size_t packed, DeclKind kind) {
        if (auto* decl = declare(node.name, kind, of, packed + node.dimensions.size())) {
            decl->keys = keys(node.dimensions, packed);
            decl->has_default = kind == DeclKind::Formal && node.initializer;
        }
        walk_all(node.dimensions);
        if (node.initializer) {
            auto object = expr(ExprKind::Object, kNone, of);
            if (is_name(node.name))
                object = expr(ExprKind::Name, string(node.name.valueText()));
            assigned(node.initializer->expr.get(), object);
        }
    }
    void handle(const DataDeclarationSyntax& node) {
        declarators(node.declarators, node.type,
                    in_procedure() ? DeclKind::Local : DeclKind::Variable);
    }
    void handle(const LocalVariableDeclarationSyntax& node) {
        declarators(node.declarators, node.type, DeclKind::Local);
    }
    void handle(const NetDeclarationSyntax& node) {
        walk(node.strength);
        walk(node.delay);
        declarators(node.declarators, node.type, DeclKind::Variable);
    }
    void handle(const UserDefinedNetDeclarationSyntax& node) {
        use(node.netType, Role::Type);
        walk(node.delay.get());
        for (const auto* each : node.declarators)
            declarator(*each, expr(ExprKind::TypeName, string(node.netType.valueText())), 0,
                       DeclKind::Variable);
    }
    void handle(const NetTypeDeclarationSyntax& node) {
        const auto of = typed(node.type);
        declare(node.name, DeclKind::Typedef, of);
        if (node.withFunction)
            walk(node.withFunction->name.get());
    }
    void handle(const ForVariableDeclarationSyntax& node) {
        if (node.type)
            for_type = typed(node.type);
        declarator(*node.declarator, for_type, packed_dims(node.type), DeclKind::Local);
    }
    Id for_type{kNone};
    void handle(const StructUnionTypeSyntax& node) {
        const auto inner = open(ScopeKind::Struct, struct_name, node);
        struct_name = {};
        structs[&node] = inner;
        inside(inner, [&] { walk_all(node.members); });
        walk_all(node.dimensions);
    }
    Token struct_name;
    void handle(const StructUnionMemberSyntax& node) {
        declarators(node.declarators, node.type, DeclKind::Variable);
    }
    void handle(const EnumTypeSyntax& node) {
        walk(node.baseType);
        // Its members are the names of the scope around it.
        auto around = scope;
        while (graph.scopes[around].kind == ScopeKind::Struct)
            around = graph.scopes[around].parent;
        inside(around, [&] {
            for (const auto* each : node.members) {
                auto* decl = declare(each->name, DeclKind::EnumMember,
                                     expr(ExprKind::Builtin, string("enum")));
                // `A[3]` is A0, A1 and A2: the language writes those.
                if (decl && !each->dimensions.empty())
                    decl->macro = decl->name;
                walk_all(each->dimensions);
                walk(each->initializer);
            }
        });
        walk_all(node.dimensions);
    }
    void handle(const TypedefDeclarationSyntax& node) {
        struct_name = node.name;
        const auto of = typed(node.type);
        struct_name = {};
        const auto packed = packed_dims(node.type);
        if (auto* decl = declare(node.name, DeclKind::Typedef, of, packed + node.dimensions.size()))
            decl->keys = keys(node.dimensions, packed);
        walk_all(node.dimensions);
    }
    void handle(const ForwardTypedefDeclarationSyntax& node) {
        declare(node.name, DeclKind::ForwardTypedef);
    }
    void handle(const ParameterDeclarationSyntax& node) {
        declarators(node.declarators, node.type, DeclKind::Parameter);
        parameters[scope] += uint8_t(node.declarators.size());
    }
    std::unordered_map<Id, uint8_t> parameters, formals_of;
    void handle(const TypeParameterDeclarationSyntax& node) {
        for (const auto* each : node.declarators) {
            Id of = kNone;
            if (each->assignment)
                of = typed(each->assignment->type);
            if (auto* decl = declare(each->name, DeclKind::TypeParameter, of))
                decl->place = parameters[scope]++;
        }
    }
    void handle(const GenvarDeclarationSyntax& node) {
        for (const auto* each : node.identifiers)
            declare(each->identifier, DeclKind::Genvar, expr(ExprKind::Builtin));
    }
    void handle(const SpecparamDeclaratorSyntax& node) {
        declare(node.name, DeclKind::Parameter, expr(ExprKind::Builtin));
        walk(node.value1.get());
        walk(node.value2);
    }
    void import_items(const SeparatedSyntaxList<PackageImportItemSyntax>& items, bool exported) {
        for (const auto* each : items) {
            if (!is_name(each->package))
                continue;
            const auto package = expr(ExprKind::TypeName, string(each->package.valueText()));
            use(each->package, Role::Type);
            behind(each->doubleColon, each->item, ExprKind::Scoped, package);
            Import import;
            import.scope = scope;
            import.package = string(each->package.valueText());
            import.exported = exported;
            std::tie(import.line, import.col) = token_pos_line1_col0(sm, each->package);
            if (is_name(each->item)) {
                import.item = string(each->item.valueText());
                use(each->item, Role::Scoped, package);
            }
            graph.imports.push_back(import);
            homes.imports.push_back(home(each->package));
        }
    }
    void handle(const PackageImportDeclarationSyntax& node) { import_items(node.items, false); }
    void handle(const PackageExportDeclarationSyntax& node) { import_items(node.items, true); }
    void handle(const PackageExportAllDeclarationSyntax& node) {
        Import import;
        import.scope = scope;
        import.exported = true;
        std::tie(import.line, import.col) = token_pos_line1_col0(sm, node.keyword);
        graph.imports.push_back(import);
        homes.imports.push_back(home(node.keyword));
    }

    // --- design units -----------------------------------------------------------------

    void handle(const ModuleDeclarationSyntax& node) {
        const auto& header = *node.header;
        const bool package = node.kind == SyntaxKind::PackageDeclaration;
        const bool interface = node.kind == SyntaxKind::InterfaceDeclaration;
        const auto inner = open(package     ? ScopeKind::Package
                                : interface ? ScopeKind::Interface
                                            : ScopeKind::Module,
                                header.name, node);
        declare(header.name,
                package     ? DeclKind::Package
                : interface ? DeclKind::Interface
                            : DeclKind::Module,
                kNone, 0, inner);
        inside(inner, [&] {
            walk_all(header.imports);
            walk(header.parameters);
            port_type = expr(ExprKind::Builtin);
            port_packed = 0;
            walk(header.ports);
            walk_all(node.members);
            end_label(node.blockName);
        });
    }
    void handle(const ExternModuleDeclSyntax& node) { use(node.header->name, Role::Type); }
    Id port_type{kNone};
    size_t port_packed{0};
    static bool says_nothing(const DataTypeSyntax* type) {
        const auto* implicit = type ? type->as_if<ImplicitTypeSyntax>() : nullptr;
        return !type || (implicit && !implicit->signing && implicit->dimensions.empty());
    }
    /// The type @p header gives.
    void port_header(const PortHeaderSyntax& header) {
        if (const auto* interface = header.as_if<InterfacePortHeaderSyntax>()) {
            if (interface->nameOrKeyword.kind == TokenKind::InterfaceKeyword) {
                port_type = expr(ExprKind::AnyInterface);
            } else {
                use(interface->nameOrKeyword, Role::Type);
                port_type =
                    through(interface->modport,
                            expr(ExprKind::TypeName, string(interface->nameOrKeyword.valueText())));
            }
            port_packed = 0;
            if (interface->modport)
                use(interface->modport->member, Role::Member,
                    expr(ExprKind::Object, kNone,
                         expr(ExprKind::TypeName, string(interface->nameOrKeyword.valueText()))));
            return;
        }
        const auto* variable = header.as_if<VariablePortHeaderSyntax>();
        const auto* net = header.as_if<NetPortHeaderSyntax>();
        const DataTypeSyntax* type = variable ? variable->dataType.get()
                                     : net    ? net->dataType.get()
                                              : nullptr;
        if (says_nothing(type) && !(variable && (variable->direction || variable->varKeyword)) &&
            !(net && (net->direction || net->netType)))
            return; // the one before it
        port_type = typed(type);
        port_packed = packed_dims(type);
    }
    void handle(const ImplicitAnsiPortSyntax& node) {
        port_header(*node.header);
        declarator(*node.declarator, port_type, port_packed, DeclKind::Port);
    }
    void handle(const ExplicitAnsiPortSyntax& node) {
        declare(node.name, DeclKind::Port, expr(ExprKind::Other));
        walk(node.expr);
    }
    void handle(const ExplicitNonAnsiPortSyntax& node) {
        declare(node.name, DeclKind::Port, expr(ExprKind::Other));
        walk(node.expr);
    }
    void handle(const PortReferenceSyntax& node) {
        use(node.name, Role::Plain);
        walk(node.select);
    }
    void handle(const PortDeclarationSyntax& node) {
        port_header(*node.header);
        const auto kind = in_procedure() ? DeclKind::Formal : DeclKind::Port;
        for (const auto* each : node.declarators)
            declarator(*each, port_type, port_packed, kind);
    }

    void instances(const SeparatedSyntaxList<HierarchicalInstanceSyntax>& list, Id of) {
        // A checker in a procedure, and `f f(1);` as `f` is being typed before the
        // `f(1);` of the next line: known from there on.
        const auto kind = in_procedure() ? DeclKind::Local : DeclKind::Instance;
        for (const auto* each : list) {
            if (each->decl) {
                declare(each->decl->name, kind, of, each->decl->dimensions.size());
                walk_all(each->decl->dimensions);
            }
            for (const auto* connection : each->connections) {
                const auto* named = connection->as_if<NamedPortConnectionSyntax>();
                if (!named) {
                    if (const auto* all = connection->as_if<WildcardPortConnectionSyntax>())
                        wildcard(all->star, of, *each);
                    walk(connection);
                    continue;
                }
                walk_all(named->attributes);
                if (named->openParen) {
                    use(named->name, Role::Port, of);
                    walk(named->expr);
                } else {
                    use(named->name, Role::Port, of, Form::ImplicitPortName);
                    use(named->name, Role::Plain, kNone, Form::ImplicitPortValue);
                }
            }
        }
    }
    void wildcard(const Token& star, Id of, const HierarchicalInstanceSyntax& instance) {
        Id named = kNone;
        for (const auto* connection : instance.connections)
            if (const auto* port = connection->as_if<NamedPortConnectionSyntax>())
                named = expr(ExprKind::Arg, string(port->name.valueText()), kNone, named);
        wildcard(star, expr(ExprKind::Call, kNone, of, named));
    }
    void wildcard(const Token& star, Id of = kNone) {
        Use each;
        each.name = string("");
        each.scope = scope;
        each.qualifier = of;
        each.role = Role::Wildcard;
        each.macro = macro_writing(star);
        add(each, star);
    }
    void handle(const HierarchyInstantiationSyntax& node) {
        use(node.type, Role::Type);
        auto of = expr(ExprKind::TypeName, string(node.type.valueText()));
        named_parameters(node.parameters, of);
        if (node.parameters && is_name(node.type)) {
            of = expr(ExprKind::Specialize, kNone, of, arguments(node.parameters));
            specialized(of, node.type);
        }
        instances(node.instances, of);
    }
    void handle(const PrimitiveInstantiationSyntax& node) {
        use(node.type, Role::Type);
        walk(node.strength);
        walk(node.delay);
        instances(node.instances, is_name(node.type)
                                      ? expr(ExprKind::TypeName, string(node.type.valueText()))
                                      : expr(ExprKind::Builtin));
    }
    void handle(const CheckerInstantiationSyntax& node) {
        type_name(*node.type);
        const auto of = type(node.type);
        named_parameters(node.parameters, of);
        instances(node.instances, of);
    }
    void handle(const BindDirectiveSyntax& node) {
        // `bind m c u(.clk(clk))` names a module, `bind top.u c ...` an instance.
        const auto* plain = node.target->as_if<IdentifierNameSyntax>();
        if (plain)
            use(plain->identifier, Role::Type);
        else
            walk(node.target.get());
        if (node.targetInstances)
            walk_all(node.targetInstances->targets);
        const auto of =
            plain ? expr(ExprKind::Object, kNone, type(node.target)) : value(node.target);
        const auto bound = open(ScopeKind::Bind, {}, node, of);
        inside(bound, [&] { walk(node.instantiation.get()); });
    }

    void handle(const GenerateBlockSyntax& node) { generate_block(node, 0, scope); }
    /// @p in: the scope around the block, which @p scope has the block's name in.
    void generate_block(const GenerateBlockSyntax& node, size_t dims, Id in) {
        const auto name = node.beginName ? node.beginName->name
                          : node.label   ? node.label->name
                                         : Token{};
        Id inner = kNone;
        inside(in, [&] { inner = open(ScopeKind::Generate, name, node); });
        declare(name, DeclKind::Block, expr(ExprKind::Scope, kNone, inner), dims, inner);
        inside(inner, [&] {
            walk_all(node.members);
            end_label(node.endName);
        });
    }
    void handle(const LoopGenerateSyntax& node) {
        // `for (genvar i = 0; i < N; ...) begin localparam N = i;`: the header is
        // outside the block.
        const auto outer = open(ScopeKind::Generate, {}, node,
                                is_name(node.identifier)
                                    ? expr(ExprKind::Name, string(node.identifier.valueText()))
                                    : kNone);
        inside(outer, [&] {
            if (node.genvar)
                declare(node.identifier, DeclKind::Genvar, expr(ExprKind::Builtin));
            else
                use(node.identifier, Role::Plain);
            walk(node.initialExpr.get());
            walk(node.stopExpr.get());
            walk(node.iterationExpr.get());
        });
        if (const auto* block = node.block->as_if<GenerateBlockSyntax>())
            generate_block(*block, 1, outer);
        else
            inside(outer, [&] { walk(node.block.get()); });
    }

    // --- interfaces ---------------------------------------------------------------------

    void handle(const ModportItemSyntax& node) {
        const auto inner = open(ScopeKind::Modport, node.name, node);
        declare(node.name, DeclKind::Modport, expr(ExprKind::Scope, kNone, inner), 0, inner);
        for (const auto* list : node.ports->ports) {
            if (const auto* simple = list->as_if<ModportSimplePortListSyntax>()) {
                for (const auto* port : simple->ports)
                    modport_port(*port, inner);
            } else if (const auto* subroutines = list->as_if<ModportSubroutinePortListSyntax>()) {
                for (const auto* port : subroutines->ports)
                    modport_port(*port, inner);
            } else if (const auto* clocking = list->as_if<ModportClockingPortSyntax>()) {
                use(clocking->name, Role::Plain);
            }
        }
    }
    void modport_port(const ModportPortSyntax& port, Id inner) {
        if (const auto* named = port.as_if<ModportNamedPortSyntax>())
            use(named->name, Role::Plain);
        else if (const auto* given = port.as_if<ModportExplicitPortSyntax>()) {
            walk(given->expr);
            const auto of = expr(ExprKind::TypeOf, kNone, value(given->expr));
            inside(inner, [&] { declare(given->name, DeclKind::ModportPort, of); });
        } else if (const auto* subroutine = port.as_if<ModportSubroutinePortSyntax>()) {
            walk(subroutine->prototype->name.get());
            const auto formals = open(ScopeKind::Subroutine, {}, *subroutine);
            inside(formals, [&] {
                walk(subroutine->prototype->returnType.get());
                walk(subroutine->prototype->portList);
            });
        }
    }
    void handle(const ClockingDeclarationSyntax& node) {
        walk(node.event.get());
        const auto inner = open(ScopeKind::Clocking, node.blockName, node);
        if (is_name(node.blockName))
            declare(node.blockName, DeclKind::Clocking, expr(ExprKind::Scope, kNone, inner), 0,
                    inner);
        const auto around = scope;
        inside(inner, [&] {
            for (const auto* member : node.items) {
                const auto* item = member->as_if<ClockingItemSyntax>();
                if (!item) {
                    inside(around, [&] { walk(member); });
                    continue;
                }
                inside(around, [&] { walk(item->direction.get()); });
                for (const auto* each : item->decls) {
                    if (each->value) {
                        declare(each->name, DeclKind::ClockVar,
                                expr(ExprKind::TypeOf, kNone, value(each->value->expr)));
                        inside(around, [&] { walk(each->value->expr.get()); });
                        continue;
                    }
                    // One name for the clocking signal and the signal.
                    declare(each->name, DeclKind::ClockVar,
                            expr(ExprKind::TypeOf, kNone,
                                 expr(ExprKind::Name, string(each->name.valueText()))));
                    use(each->name, Role::Plain, kNone, Form::Plain, around);
                }
            }
            end_label(node.endBlockName);
        });
    }
    void handle(const DefaultClockingReferenceSyntax& node) { use(node.name, Role::Plain); }

    // --- classes ------------------------------------------------------------------------

    void handle(const ClassDeclarationSyntax& node) {
        const auto inner = open(ScopeKind::Class, node.name, node);
        declare(node.name, DeclKind::Class, kNone, 0, inner);
        inside(inner, [&] {
            walk(node.parameters);
            if (node.extendsClause) {
                type_name(*node.extendsClause->baseName);
                graph.scopes[inner].base = type(node.extendsClause->baseName);
                call_arguments(node.extendsClause->arguments,
                               expr(ExprKind::Member, string("new"), expr(ExprKind::Super)));
            }
            if (node.implementsClause) {
                std::vector<Id> each;
                for (const auto* name : node.implementsClause->interfaces) {
                    type_name(*name);
                    each.push_back(type(name));
                }
                Id chain = kNone;
                for (const auto id : std::views::reverse(each))
                    chain = expr(ExprKind::Arg, kNone, id, chain);
                graph.scopes[inner].implements = chain;
                graph.scopes[inner].is_interface =
                    node.implementsClause->keyword.kind == TokenKind::ExtendsKeyword;
            }
            walk_all(node.items);
            end_label(node.endBlockName);
        });
    }
    void handle(const ClassPropertyDeclarationSyntax& node) {
        const auto first = graph.decls.size();
        walk(node.declaration.get());
        for (const auto& token : node.qualifiers)
            if (token.kind == TokenKind::StaticKeyword)
                for (auto i = first; i < graph.decls.size(); ++i)
                    graph.decls[i].is_static = true;
    }
    static bool has(const TokenList& qualifiers, TokenKind kind) {
        return std::ranges::any_of(qualifiers,
                                   [&](const Token& token) { return token.kind == kind; });
    }
    void handle(const ClassMethodDeclarationSyntax& node) {
        subroutine(*node.declaration, has(node.qualifiers, TokenKind::VirtualKeyword),
                   has(node.qualifiers, TokenKind::StaticKeyword));
    }
    void handle(const ClassMethodPrototypeSyntax& node) {
        prototype(*node.prototype, DeclKind::Prototype,
                  has(node.qualifiers, TokenKind::VirtualKeyword),
                  has(node.qualifiers, TokenKind::StaticKeyword),
                  has(node.qualifiers, TokenKind::ExternKeyword));
    }
    void constraint(const NameSyntax& name) {
        if (const auto* plain = name.as_if<IdentifierNameSyntax>())
            declare(plain->identifier, DeclKind::Constraint, expr(ExprKind::Builtin));
        else
            name.visit(*this);
    }
    void handle(const ConstraintPrototypeSyntax& node) { constraint(*node.name); }
    void handle(const ConstraintDeclarationSyntax& node) {
        constraint(*node.name);
        const auto* outside = node.name->as_if<ScopedNameSyntax>();
        const auto inner =
            open(ScopeKind::Subroutine, {}, node, outside ? value(outside->left) : kNone);
        inside(inner, [&] { walk(node.block.get()); });
    }
    void handle(const LoopConstraintSyntax& node) {
        const auto inner = open(ScopeKind::Block, {}, node);
        inside(inner, [&] {
            loop_list(*node.loopList);
            walk(node.constraints.get());
        });
    }

    // --- subroutines --------------------------------------------------------------------

    void handle(const FunctionDeclarationSyntax& node) { subroutine(node, false, false); }
    void subroutine(const FunctionDeclarationSyntax& node, bool is_virtual, bool is_static) {
        const auto& proto = *node.prototype;
        const auto* outside = proto.name->as_if<ScopedNameSyntax>();
        const auto inner = open_subroutine(
            proto, node,
            outside && outside->separator.kind == TokenKind::DoubleColon ? value(outside->left)
                                                                         : kNone);
        for (const auto* each : proto.specifiers)
            is_virtual |= each->keyword.kind == TokenKind::ExtendsKeyword;
        if (!outside) {
            // Returned types are looked up around it, formals within.
            const auto returned = typed(proto.returnType);
            if (auto* decl = declare_subroutine(proto, DeclKind::Subroutine, returned, inner)) {
                decl->is_virtual = is_virtual;
                decl->is_static = is_static;
            }
        } else {
            walk(outside);
            inside(inner, [&] { walk(proto.returnType.get()); });
        }
        inside(inner, [&] {
            formals(proto.portList);
            const auto name = graph.scopes[inner].name;
            const auto outer = std::exchange(returned, name == kNone || is_constructor(proto)
                                                           ? kNone
                                                           : expr(ExprKind::Name, name));
            walk_all(node.items);
            returned = outer;
            end_label(node.endBlockName);
        });
    }
    /// The scope has the method's name, `C::` left out: a prototype and its body
    /// find each other by it.
    Id open_subroutine(const FunctionPrototypeSyntax& proto, const SyntaxNode& node,
                       Id base = kNone) {
        const NameSyntax* name = proto.name;
        if (const auto* outside = name->as_if<ScopedNameSyntax>())
            name = outside->right;
        const auto inner = open(ScopeKind::Subroutine, subroutine_name_token(proto), node, base);
        if (const auto* plain = name->as_if<IdentifierNameSyntax>();
            plain && is_name(plain->identifier))
            graph.scopes[inner].name = string(plain->identifier.valueText());
        else if (name->kind == SyntaxKind::ConstructorName)
            graph.scopes[inner].name = string("new");
        return inner;
    }
    /// A constructor has a declaration of its own: its arguments have names.
    Decl* declare_subroutine(const FunctionPrototypeSyntax& proto, DeclKind kind, Id returned,
                             Id inner) {
        const auto name = subroutine_name_token(proto);
        if (auto* decl = declare(name, kind, returned, packed_dims(proto.returnType), inner))
            return decl;
        if (!is_constructor(proto))
            return nullptr;
        auto& decl = imply("new", kind, name);
        decl.inner = inner;
        return &decl;
    }
    void prototype(const FunctionPrototypeSyntax& proto, DeclKind kind, bool is_virtual,
                   bool is_static, bool is_extern = false) {
        const auto inner = open_subroutine(proto, proto);
        const auto returned = typed(proto.returnType);
        if (proto.name->as_if<ScopedNameSyntax>())
            walk(proto.name.get());
        else if (auto* decl = declare_subroutine(proto, kind, returned, inner)) {
            decl->is_virtual = is_virtual;
            decl->is_static = is_static;
            decl->is_extern = is_extern;
        }
        inside(inner, [&] { formals(proto.portList); });
    }
    void handle(const FunctionPrototypeSyntax& node) {
        prototype(node, DeclKind::Subroutine, false, false);
    }
    void formals(const FunctionPortListSyntax* list) {
        if (!list)
            return;
        Id type = expr(ExprKind::Builtin);
        size_t packed = 0;
        for (const auto* base : list->ports) {
            const auto* port = base->as_if<FunctionPortSyntax>();
            if (!port) {
                walk(base);
                continue;
            }
            walk_all(port->attributes);
            if (!says_nothing(port->dataType) || port->direction || port->varKeyword) {
                type = typed(port->dataType);
                packed = packed_dims(port->dataType);
            }
            declarator(*port->declarator, type, packed, DeclKind::Formal);
        }
    }
    void handle(const FunctionPortListSyntax& node) { formals(&node); }

    // `property p(a); ...`, `sequence`, `let`: called like a subroutine.
    void items(const AssertionItemPortListSyntax* list) {
        if (!list)
            return;
        Id of = expr(ExprKind::Builtin);
        for (const auto* port : list->ports) {
            walk_all(port->attributes);
            if (!says_nothing(port->type))
                of = typed(port->type);
            declare(port->name, DeclKind::Formal, of, port->dimensions.size());
            walk_all(port->dimensions);
            walk(port->defaultValue);
        }
    }
    template <typename F> void callable(const Token& name, const SyntaxNode& node, F&& body) {
        const auto inner = open(ScopeKind::Subroutine, name, node);
        declare(name, DeclKind::Subroutine, expr(ExprKind::Builtin), 0, inner);
        inside(inner, body);
    }
    void handle(const PropertyDeclarationSyntax& node) {
        callable(node.name, node, [&] {
            items(node.portList);
            walk_all(node.variables);
            walk(node.propertySpec.get());
            end_label(node.endBlockName);
        });
    }
    void handle(const SequenceDeclarationSyntax& node) {
        callable(node.name, node, [&] {
            items(node.portList);
            walk_all(node.variables);
            walk(node.seqExpr.get());
            end_label(node.endBlockName);
        });
    }
    void handle(const LetDeclarationSyntax& node) {
        callable(node.identifier, node, [&] {
            items(node.portList);
            walk(node.expr.get());
        });
    }
    void handle(const CheckerDeclarationSyntax& node) {
        const auto inner = open(ScopeKind::Module, node.name, node);
        declare(node.name, DeclKind::Module, kNone, 0, inner);
        inside(inner, [&] {
            items(node.portList);
            walk_all(node.members);
            end_label(node.endBlockName);
        });
    }
    void handle(const RandSequenceStatementSyntax& node) {
        const auto inner = open(ScopeKind::Block, {}, node);
        inside(inner, [&] {
            use(node.firstProduction, Role::Plain);
            for (const auto* production : node.productions) {
                walk(production->dataType);
                callable(production->name, *production, [&] {
                    formals(production->portList);
                    walk_all(production->rules);
                });
            }
        });
    }
    void handle(const RsProdItemSyntax& node) {
        use(node.name, Role::Plain);
        call_arguments(node.argList, expr(ExprKind::Name, string(node.name.valueText())));
    }

    // --- statements ---------------------------------------------------------------------

    void label(const StatementSyntax& node) {
        if (node.label)
            declare(node.label->name, DeclKind::Block, expr(ExprKind::Builtin));
    }
    void handle(const BlockStatementSyntax& node) {
        const auto name = node.blockName ? node.blockName->name
                          : node.label   ? node.label->name
                                         : Token{};
        const auto inner = open(ScopeKind::Block, name, node);
        declare(name, DeclKind::Block, expr(ExprKind::Scope, kNone, inner), 0, inner);
        inside(inner, [&] {
            walk_all(node.items);
            end_label(node.endBlockName);
        });
    }
    void handle(const ForLoopStatementSyntax& node) {
        label(node);
        const auto inner = open(ScopeKind::Block, {}, node);
        inside(inner, [&] {
            for_type = expr(ExprKind::Builtin);
            walk_all(node.initializers);
            walk(node.stopExpr);
            walk_all(node.steps);
            walk(node.statement.get());
        });
    }
    void loop_list(const ForeachLoopListSyntax& node) {
        walk(node.arrayName.get());
        auto array = value(node.arrayName);
        for (const auto* each : node.loopVariables) {
            if (const auto* name = each->as_if<IdentifierNameSyntax>())
                declare(name->identifier, DeclKind::Local, expr(ExprKind::Key, kNone, array));
            array = expr(ExprKind::Select, kNone, array);
        }
    }
    void handle(const ForeachLoopStatementSyntax& node) {
        label(node);
        const auto inner = open(ScopeKind::Block, {}, node);
        inside(inner, [&] {
            loop_list(*node.loopList);
            walk(node.statement.get());
        });
    }
    void handle(const NamedLabelSyntax& node) {
        declare(node.name, DeclKind::Block, expr(ExprKind::Builtin));
    }

    // --- coverage -----------------------------------------------------------------------

    void handle(const CovergroupDeclarationSyntax& node) {
        const auto inner = open(ScopeKind::Covergroup, node.name, node);
        if (node.extends)
            use(node.name, Role::Plain);
        else
            declare(node.name, DeclKind::Covergroup, expr(ExprKind::Scope, kNone, inner), 0, inner);
        inside(inner, [&] {
            formals(node.portList);
            if (const auto* sample =
                    node.event ? node.event->as_if<WithFunctionSampleSyntax>() : nullptr) {
                const auto called = open(ScopeKind::Subroutine, {}, *sample);
                imply("sample", DeclKind::Subroutine, sample->sample).inner = called;
                inside(called, [&] { formals(sample->portList); });
            } else
                walk(node.event);
            walk_all(node.members);
            end_label(node.endBlockName);
        });
    }
    void handle(const CoverpointSyntax& node) {
        walk(node.type.get());
        cover(node, ScopeKind::Coverpoint, node.label, [&] {
            walk(node.expr.get());
            walk(node.iff);
            walk_all(node.members);
        });
    }
    void handle(const CoverCrossSyntax& node) {
        cover(node, ScopeKind::Block, node.label, [&] {
            walk_all(node.items);
            walk(node.iff);
            walk_all(node.members);
        });
    }
    template <typename F>
    void cover(const MemberSyntax& node, ScopeKind kind, const NamedLabelSyntax* name, F&& body) {
        const auto token = name ? name->name : Token{};
        const auto inner = open(kind, token, node);
        declare(token, DeclKind::Coverpoint, expr(ExprKind::Scope, kNone, inner), 0, inner);
        inside(inner, body);
    }
    void handle(const CoverageBinsSyntax& node) {
        declare(node.name, DeclKind::Coverpoint, expr(ExprKind::Builtin));
        visitDefault(node);
    }
    void handle(const BinsSelectionSyntax& node) {
        declare(node.name, DeclKind::Coverpoint, expr(ExprKind::Builtin));
        visitDefault(node);
    }

    // --- names of no object ---------------------------------------------------------------

    void handle(const AttributeSpecSyntax& node) {
        use(node.name, Role::Foreign);
        walk(node.value);
    }
    void handle(const ConfigDeclarationSyntax&) {}
    void handle(const UdpDeclarationSyntax& node) {
        const auto inner = open(ScopeKind::Module, node.name, node);
        declare(node.name, DeclKind::Module, kNone, 0, inner);
    }
    void handle(const DPIExportSyntax& node) {
        use(node.c_identifier, Role::Foreign);
        use(node.name, Role::Plain);
    }
    void handle(const DPIImportSyntax& node) {
        use(node.c_identifier, Role::Foreign);
        walk(node.method.get());
    }
    void handle(const IdWithExprCoverageBinInitializerSyntax& node) {
        use(node.id, Role::Plain);
        walk(node.withClause.get());
    }

    void visitToken(Token token) {
        if (is_name(token) && !done.contains(key(token)))
            use(token, Role::Unhandled);
    }
};

/// The innermost scope around a place.  By the order of the whole text, not by the
/// file: one file can open a scope that goes on in the next.
class Enclosing {
  public:
    explicit Enclosing(Builder& builder) : builder_(builder), by_start_(builder.extents.size()) {
        std::iota(by_start_.begin(), by_start_.end(), Id(1));
        // They are opened in this order but for a few, and to compare places in two files
        // is a walk up their `include`s.
        const auto earlier = [&](Id a, Id b) { return before(start(a), start(b)); };
        if (!std::ranges::is_sorted(by_start_, earlier))
            std::ranges::stable_sort(by_start_, earlier);
    }
    Id operator()(slang::SourceLocation at) const {
        const auto after = std::ranges::partition_point(
            by_start_, [&](Id scope) { return before(start(scope), at); });
        auto scope = after == by_start_.begin() ? Id(0) : *std::prev(after);
        while (scope != 0 && !before(at, builder_.extents[scope - 1].end))
            scope = builder_.graph.scopes[scope].parent;
        return scope;
    }
    /// What was read of a file, once.
    struct Text {
        uint32_t file{0};
        uint32_t by{0}; ///< the file that `include`s it; the root: itself
        slang::SourceLocation from{}, to{};
        /// Around where it begins: one that ends in it, as well as one that ends behind it.
        Id scope{0};
        Id leaves{kNone}; ///< Graph::leaves
    };
    /// Finds the scopes of @p texts, which are in the order they begin in, each in or behind
    /// the ones before it.  In one pass: to compare two places is a walk up their `include`s.
    void place(std::vector<Text>& texts) const {
        const auto& scopes = builder_.graph.scopes;
        // What the whole text does not end is around the last scope, if any is.
        std::vector<Id> around;
        for (auto scope = by_start_.empty() ? Id(0) : by_start_.back(); scope != 0;
             scope = scopes[scope].parent)
            around.push_back(scope);
        std::vector<bool> never_ends(scopes.size(), false);
        for (const auto scope : std::views::reverse(around)) {
            if (builder_.extents[scope - 1].ended)
                break;
            never_ends[scope] = true;
        }

        std::vector<size_t> open; // of by_start_, from the outermost in
        size_t next = 0;
        const auto go_to = [&](slang::SourceLocation at) {
            for (; next < by_start_.size() && before(start(by_start_[next]), at); ++next) {
                while (!open.empty() && by_start_[open.back()] != scopes[by_start_[next]].parent)
                    open.pop_back();
                open.push_back(next);
            }
            while (!open.empty() && !never_ends[by_start_[open.back()]] &&
                   !before(at, builder_.extents[by_start_[open.back()] - 1].end))
                open.pop_back();
        };
        struct Read {
            Text& text;
            size_t first; ///< of by_start_, that it can have opened
        };
        std::vector<Read> reading; // each in the one before it
        const auto end_last = [&] {
            const auto [text, first] = reading.back();
            reading.pop_back();
            go_to(text.to);
            std::string path;
            for (auto each = std::ranges::lower_bound(open, first); each != open.end(); ++each)
                path.append(path.empty() ? "" : " ")
                    .append(builder_.graph.text(scopes[by_start_[*each]].name));
            if (!path.empty())
                text.leaves = builder_.string(path);
        };
        for (auto& text : texts) {
            while (!reading.empty() && !before(text.from, reading.back().text.to))
                end_last();
            go_to(text.from);
            text.scope = open.empty() ? 0 : by_start_[open.back()];
            reading.push_back({text, next});
        }
        while (!reading.empty())
            end_last();
    }

  private:
    slang::SourceLocation start(Id scope) const { return builder_.extents[scope - 1].start; }
    bool before(slang::SourceLocation a, slang::SourceLocation b) const {
        return builder_.sm.isBeforeInCompilationUnit(a, b).value_or(false);
    }
    Builder& builder_;
    std::vector<Id> by_start_;
};

/// The directives of the conditionals of a tree, in the order of the whole text.  Not those of
/// a guard, which has all the text of a file in it: every configuration reads that once.
class Conditionals : public SyntaxVisitor<Conditionals> {
  public:
    explicit Conditionals(const SyntaxTree& tree) : sm_(tree.sourceManager()) {
        tree.root().visit(*this);
        for (const auto& [buffer, file] : files_)
            if (!file.guard.empty() && branch_end(file.first, all_.size()) == file.last) {
                all_[file.first - 1].step = Step::None;
                all_[file.last].step = Step::None;
            }
    }
    /// Whether @p from is in a branch that ends before @p to.
    bool ends_between(slang::SourceLocation from, slang::SourceLocation to) const {
        const auto behind = [&](slang::SourceLocation place) {
            const auto is_before = [&](const Directive& each) {
                return sm_.isBeforeInCompilationUnit(each.place, place).value_or(false);
            };
            return size_t(std::ranges::partition_point(all_, is_before) - all_.begin());
        };
        const auto last = behind(to);
        return branch_end(behind(from), last) != last;
    }

  private:
    friend SyntaxVisitor<Conditionals>;
    enum class Step : uint8_t { None, In, Over, Out };
    struct Directive {
        slang::SourceLocation place;
        Step step;
    };
    struct File {
        size_t things{0};         ///< tokens and directives so far
        std::string_view guard{}; ///< the name that it begins with asking for, and then defines
        size_t first{0};          ///< the directive behind that
        size_t last{0};           ///< the directive that the file ends with, or none
    };
    /// The first from @p at on that ends the branch @p at is in, or @p end.
    size_t branch_end(size_t at, size_t end) const {
        for (size_t depth = 0; at < end; ++at) {
            const auto step = all_[at].step;
            if (depth == 0 && (step == Step::Over || step == Step::Out))
                return at;
            depth += step == Step::In;
            depth -= step == Step::Out;
        }
        return end;
    }
    void add(File& file, slang::SourceLocation place, Step step) {
        file.last = all_.size();
        all_.push_back({place, step});
    }
    void visitToken(Token token) {
        for (const auto& trivia : token.trivia()) {
            for (const auto& each : trivia.getSkippedTokens())
                visitToken(each);
            const auto* syntax = trivia.syntax();
            if (!syntax)
                continue;
            if (trivia.kind == slang::parsing::TriviaKind::SkippedSyntax) {
                syntax->visit(*this);
                continue;
            }
            const auto place = sm_.getFullyExpandedLoc(syntax->getFirstToken().location());
            auto& file = files_[place.buffer().getId()];
            const auto things = file.things++;
            file.last = kNowhere;
            switch (syntax->kind) {
            case SyntaxKind::IfNDefDirective:
                if (things == 0)
                    file.guard = syntax->as<ConditionalBranchDirectiveSyntax>()
                                     .expr->getFirstToken()
                                     .valueText();
                [[fallthrough]];
            case SyntaxKind::IfDefDirective:
                add(file, place, Step::In);
                if (things == 0)
                    file.first = all_.size();
                break;
            case SyntaxKind::ElsIfDirective:
            case SyntaxKind::ElseDirective:
                add(file, place, Step::Over);
                break;
            case SyntaxKind::EndIfDirective:
                add(file, place, Step::Out);
                break;
            default:
                break;
            }
            if (things == 1 && (syntax->kind != SyntaxKind::DefineDirective ||
                                file.guard != syntax->as<DefineDirectiveSyntax>().name.valueText()))
                file.guard = {};
        }
        if (token.kind != TokenKind::EndOfFile) {
            auto& file = files_[sm_.getFullyExpandedLoc(token.location()).buffer().getId()];
            if (++file.things <= 2)
                file.guard = {};
            file.last = kNowhere;
        }
    }
    static constexpr auto kNowhere = size_t(-1);
    const slang::SourceManager& sm_;
    std::vector<Directive> all_;
    std::unordered_map<uint32_t, File> files_; ///< by buffer: one for each time it is read
};

/// The tokens a syntax error made the parser skip.
struct SkippedTokens : SyntaxVisitor<SkippedTokens> {
    std::vector<Token> tokens;
    bool skipped{false};
    void visitToken(Token token) {
        for (const auto& trivia : token.trivia()) {
            const auto outer = std::exchange(skipped, true);
            for (const auto& each : trivia.getSkippedTokens())
                visitToken(each);
            if (trivia.kind == slang::parsing::TriviaKind::SkippedSyntax && trivia.syntax())
                trivia.syntax()->visit(*this);
            skipped = outer;
        }
        if (skipped)
            tokens.push_back(token);
    }
};

} // namespace

std::vector<FileGraph> build(const SyntaxTree& tree, std::span<const std::string> only,
                             const std::vector<CallText>* calls,
                             std::span<const KeptOut> kept_out) {
    const perf_trace::ScopedPhase phase(perf_trace::Phase::Names);
    const auto& sm = tree.sourceManager();
    Builder builder(sm);
    for (const auto& each : tree.getPreprocessorMetadata().pasted) {
        const auto& [part, whole, offset] = each;
        builder.pasted.insert(each);
        if (whole.valid())
            builder.wholes.insert(whole);
    }
    if (calls)
        builder.calls = *calls;
    auto& index = builder.index;
    for (const auto& uri : only) // one the tree has no text of as well
        index.intern_source_file(uri);
    tree.root().visit(builder);
    builder.give();

    const Enclosing scope_at(builder);
    const slang::SourceLocation root_text(tree.getSourceBufferIds().front(), 0);
    const auto root = builder.files.for_location(index, sm, root_text);
    std::vector<Enclosing::Text> texts{
        {root, root, root_text, sm.getFullyExpandedLoc(tree.root().getLastToken().location())}};
    for (const auto& include : tree.getIncludeDirectives()) {
        if (!include.syntax || !include.buffer.id.valid())
            continue;
        const slang::SourceLocation text(include.buffer.id, 0);
        texts.push_back(
            {builder.files.for_location(index, sm, text),
             builder.files.for_location(
                 index, sm, sm.getFullyExpandedLoc(include.syntax->directive.location())),
             text, text + sm.getSourceText(include.buffer.id).size()});
    }
    scope_at.place(texts);
    // The scopes that each file's text stands in: those of its `include`s.
    std::vector<std::vector<Id>> stands_in(index.source_files.size());
    for (const auto& text : texts | std::views::drop(1))
        stands_in[text.file].push_back(text.scope);
    for (const auto& [at, file] : kept_out)
        texts.push_back({index.intern_source_file(file), builder.files.for_location(index, sm, at),
                         at, at, scope_at(at)});

    // `alu ref (.clk(clk));`: of a name in it is known where it stands.
    if (!calls && !const_cast<SyntaxTree&>(tree).diagnostics().empty()) {
        SkippedTokens skipped;
        tree.root().visit(skipped);
        const auto separates = [](TokenKind kind) {
            return kind == TokenKind::Dot || kind == TokenKind::DoubleColon;
        };
        auto before = TokenKind::Unknown;
        // Of a path, by the index of the token behind it.
        std::unordered_map<size_t, Id> paths;
        for (size_t i = 0; i < skipped.tokens.size(); ++i) {
            const auto& token = skipped.tokens[i];
            if (Builder::is_name(token)) {
                builder.scope = scope_at(sm.getFullyExpandedLoc(token.location()));
                builder.use(token, separates(before) ? Role::Unhandled : Role::Skipped);
                // `pkg::cls:: x;` in a class, where the parser sees no declaration.
                Id base = kNone;
                if (separates(before))
                    if (const auto it = paths.find(i - 1); it != paths.end())
                        base = it->second;
                if (!separates(before) || base != kNone) {
                    const auto path = builder.expr(!separates(before)         ? ExprKind::Name
                                                   : before == TokenKind::Dot ? ExprKind::Member
                                                                              : ExprKind::Scoped,
                                                   builder.string(token.valueText()), base);
                    // `#(...)`, which makes no other class of it for what is asked here.
                    auto next = i + 1;
                    if (next + 1 < skipped.tokens.size() &&
                        skipped.tokens[next].kind == TokenKind::Hash &&
                        skipped.tokens[next + 1].kind == TokenKind::OpenParenthesis) {
                        int depth = 0;
                        for (++next; next < skipped.tokens.size(); ++next) {
                            const auto kind = skipped.tokens[next].kind;
                            depth += int(kind == TokenKind::OpenParenthesis) -
                                     int(kind == TokenKind::CloseParenthesis);
                            if (depth == 0)
                                break;
                        }
                        ++next;
                    }
                    paths.emplace(next, path);
                    if (next < skipped.tokens.size() && separates(skipped.tokens[next].kind))
                        builder.behind(
                            skipped.tokens[next],
                            next + 1 < skipped.tokens.size() ? skipped.tokens[next + 1] : Token(),
                            skipped.tokens[next].kind == TokenKind::Dot ? ExprKind::Member
                                                                        : ExprKind::Scoped,
                            path);
                }
            }
            before = token.kind;
        }
    }

    std::vector<std::set<std::string>> unexpanded(index.source_files.size());
    for (const auto& diag : const_cast<SyntaxTree&>(tree).diagnostics()) {
        if (diag.code != slang::diag::UnknownDirective || diag.args.empty())
            continue;
        const auto* macro = std::get_if<std::string>(&diag.args.front());
        if (!macro || macro->size() < 2)
            continue;
        const auto home =
            builder.files.for_location(index, sm, sm.getFullyExpandedLoc(diag.location));
        if (home >= unexpanded.size())
            unexpanded.resize(home + 1);
        unexpanded[home].insert(macro->substr(1));
    }

    std::vector<std::vector<std::pair<Pasted, std::string_view>>> pasted(index.source_files.size());
    for (auto [at, whole, offset] : builder.pasted) {
        const auto call = sm.getFullyExpandedLoc(at);
        while (sm.isMacroArgLoc(at))
            at = sm.getOriginalLoc(at);
        if (!sm.isFileLoc(at))
            continue; // the macro's own text
        const auto home = builder.files.for_location(index, sm, at);
        if (home >= pasted.size())
            pasted.resize(home + 1);
        const auto made = builder.whole_names.find(whole);
        pasted[home].push_back(
            {{int(sm.getFileLineNumber(at)), lsp_column(sm, at), kNone,
              int(sm.getFileLineNumber(call)), lsp_column(sm, call), uint32_t(offset)},
             made == builder.whole_names.end() ? std::string_view{} : made->second});
    }

    builder.homes.scopes[0] = root;
    const auto& whole = builder.graph;
    const auto& homes = builder.homes;
    std::vector<Graph> graphs(index.source_files.size()); // each file has been met
    std::vector<Id> around(graphs.size(), kNone);
    const auto is_in = [&](Id scope, Id outer) {
        while (scope != outer && scope != kNone)
            scope = whole.scopes[scope].parent;
        return scope == outer;
    };
    // @p home writes something in @p scope: of the scopes its text stands in, the one that
    // is around that, or that ends in the file before it.
    const auto writes_in = [&](uint32_t home, Id scope) {
        if (around[home] != kNone)
            return;
        around[home] = 0;
        if (home >= stands_in.size())
            return;
        for (const auto stands : stands_in[home])
            if (is_in(scope, stands) && is_in(stands, around[home]))
                around[home] = stands;
        if (around[home] == 0)
            for (const auto stands : stands_in[home])
                if (is_in(stands, scope))
                    around[home] = stands;
    };
    std::vector<bool> goes_on(whole.scopes.size(), false); // in a file that did not open it
    const auto sort_out = [&](const auto& from, const auto& home_of, auto Graph::*table) {
        for (size_t i = 0; i < from.size(); ++i)
            if (const auto home = home_of[i]; home < graphs.size()) {
                (graphs[home].*table).push_back(from[i]);
                writes_in(home, from[i].scope);
                if (homes.scopes[from[i].scope] != home)
                    goes_on[from[i].scope] = true;
            }
    };
    sort_out(whole.decls, homes.decls, &Graph::decls);
    sort_out(whole.uses, homes.uses, &Graph::uses);
    sort_out(whole.imports, homes.imports, &Graph::imports);
    sort_out(whole.specialized, homes.specialized, &Graph::specialized);
    for (const auto& text : texts)
        if (text.leaves != kNone && graphs[text.file].leaves == kNone) {
            writes_in(text.file, text.scope);
            graphs[text.file].leaves = text.leaves;
        }
    for (const auto& text : texts)
        if (text.by < graphs.size() && text.file != text.by) {
            writes_in(text.by, text.scope);
            goes_on[text.scope] = true;
            graphs[text.by].includes.push_back({text.file, text.scope, graphs[text.file].leaves});
        }
    // Those and the methods written outside of their class.
    std::vector<std::vector<Id>> kept(graphs.size());
    for (Id id = 0; id < whole.scopes.size(); ++id)
        if (const auto home = homes.scopes[id];
            home < graphs.size() && around[home] != kNone && id != around[home] &&
            (goes_on[id] ||
             (whole.scopes[id].kind == ScopeKind::Subroutine && whole.scopes[id].base != kNone)))
            kept[home].push_back(id);
    std::vector<bool> wanted(graphs.size(), only.empty());
    for (const auto& uri : only)
        if (const auto it = index.source_file_ids.find(uri); it != index.source_file_ids.end())
            wanted[it->second] = true;
    std::optional<Conditionals> conditionals; // few trees have such a scope
    Extract extract(whole, homes.scopes, [&](Id scope) {
        if (scope == 0)
            return false;
        if (!conditionals)
            conditionals.emplace(tree);
        const auto& extent = builder.extents[scope - 1];
        return conditionals->ends_between(extent.start, extent.end);
    });
    std::vector<FileGraph> result;
    for (uint32_t home = 0; home < graphs.size(); ++home) {
        if (!wanted[home])
            continue;
        auto graph = around[home] == kNone
                         ? Graph{}
                         : extract(std::move(graphs[home]), home, around[home], kept[home]);
        if (graph.scopes.empty())
            graph.scopes.push_back({});
        const auto map = [&](uint32_t& file) {
            const auto& uri = index.source_files[file];
            const auto it = std::ranges::find(graph.files, uri);
            file = uint32_t(it - graph.files.begin());
            if (it == graph.files.end())
                graph.files.push_back(uri);
        };
        if (home < unexpanded.size())
            graph.unexpanded.assign(unexpanded[home].begin(), unexpanded[home].end());
        if (home < pasted.size()) {
            for (auto& [each, name] : pasted[home]) {
                each.name = graph.find(name);
                graph.pasted.push_back(each);
            }
            std::ranges::sort(graph.pasted);
            graph.pasted.erase(std::ranges::unique(graph.pasted).begin(), graph.pasted.end());
        }
        for (auto& decl : graph.decls)
            map(decl.file);
        for (auto& each : graph.includes)
            map(each.file);
        for (auto& each : graph.goes_on)
            map(each.file);
        result.push_back(
            {index.source_files[home], std::make_shared<const Graph>(std::move(graph))});
    }
    return result;
}

} // namespace names
