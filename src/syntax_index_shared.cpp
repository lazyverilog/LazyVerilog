#include "syntax_index_shared.hpp"
#include "port_order.hpp"

#include "lsp_position.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

using namespace slang;
using namespace slang::syntax;

slang::parsing::Token subroutine_name_token(const FunctionPrototypeSyntax& proto) {
    if (const auto* id = proto.name->as_if<IdentifierNameSyntax>())
        return id->identifier;
    if (proto.name->kind == SyntaxKind::ConstructorName)
        return proto.name->as<KeywordNameSyntax>().keyword;
    return proto.keyword;
}

bool is_constructor(const FunctionPrototypeSyntax& proto) {
    return proto.name->kind == SyntaxKind::ConstructorName;
}

const FunctionPrototypeSyntax* member_subroutine_prototype(const MemberSyntax& member) {
    if (const auto* fn = member.as_if<FunctionDeclarationSyntax>())
        return fn->prototype;
    if (const auto* dpi = member.as_if<DPIImportSyntax>())
        return dpi->method;
    return nullptr;
}

void for_each_macro_usage_in_arguments(const MacroUsageSyntax& usage,
                                       const std::function<void(slang::parsing::Token)>& f) {
    if (!usage.args)
        return;
    // An argument is a flat token list: `A(`B(`C)) holds `B ( `C ) as is.
    for (const auto* arg : usage.args->args) {
        for (const auto token : arg->tokens) {
            if (token.kind == slang::parsing::TokenKind::Directive &&
                token.directiveKind() == SyntaxKind::MacroUsage &&
                token.valueText().size() > 1)
                f(token);
        }
    }
}

std::string macro_body_text(const DefineDirectiveSyntax& def) {
    std::string body;
    for (const auto& token : def.body)
        body += token.toString();
    return trim_copy(body);
}

MacroEntry macro_entry_from_define(SyntaxIndex& index, SourceFileIdResolver& resolver,
                                   const slang::SourceManager& sm,
                                   const DefineDirectiveSyntax& def, bool with_body) {
    MacroEntry mac;
    mac.name = std::string(def.name.valueText());
    mac.file_id = resolver.for_declaration_token(index, sm, def.name);
    if (def.formalArguments) {
        mac.is_function_like = true;
        for (const auto* arg : def.formalArguments->args) {
            if (arg)
                mac.params.push_back(std::string(arg->name.valueText()));
        }
    }
    std::tie(mac.line, mac.col) = token_pos_line1_col0(sm, def.name);
    if (with_body)
        mac.body = macro_body_text(def);
    return mac;
}

void index_clocking_block(const ClockingDeclarationSyntax& block, SyntaxIndex& index,
                          SourceFileIdResolver& resolver, const slang::SourceManager& sm,
                          const std::string& scope) {
    // `default clocking @(posedge clk);` has no name and nothing can address it.
    if (block.blockName.valueText().empty())
        return;
    const auto push = [&](const slang::parsing::Token& name, std::string type, std::string kind,
                          std::string parent) {
        if (!resolver.wants_declaration(index, sm, name))
            return;
        auto [line, col] = token_pos_line1_col0(sm, name);
        index.values.push_back(ValueEntry{.name = token_value_text(name),
                                          .type = std::move(type),
                                          .kind = std::move(kind),
                                          .parent_scope = std::move(parent),
                                          .file_id = resolver.for_declaration_token(index, sm, name),
                                          .line = line,
                                          .col = col});
    };
    push(block.blockName, "clocking", "clocking", scope);
    const auto block_scope = scope + "." + token_value_text(block.blockName);
    for (const auto* item_base : block.items) {
        const auto* item = item_base ? item_base->as_if<ClockingItemSyntax>() : nullptr;
        if (!item)
            continue;
        const auto& dir = *item->direction;
        // `input`, `output`, `inout` or `input ... output ...`, as written.
        std::string direction(dir.input.rawText());
        if (dir.output)
            direction += (direction.empty() ? "" : " ") + std::string(dir.output.rawText());
        for (const auto* decl : item->decls) {
            if (decl)
                push(decl->name, direction, "clockvar", block_scope);
        }
    }
}

std::string make_subroutine_signature(const FunctionPrototypeSyntax& proto,
                                      const std::string& name,
                                      const slang::SourceManager& sm) {
    const bool is_task =
        proto.keyword.kind == slang::parsing::TokenKind::TaskKeyword;
    const std::string ports =
        proto.portList ? trim_copy(proto.portList->toString()) : "";

    std::string formatted_ports;
    if (ports.size() >= 2 && ports.front() == '(' && ports.back() == ')') {
        auto inner = trim_copy(ports.substr(1, ports.size() - 2));
        if (inner.empty()) {
            formatted_ports = "()";
        } else {
            std::vector<std::string> parts;
            size_t start = 0;
            while (start <= inner.size()) {
                auto comma = inner.find(',', start);
                if (comma == std::string::npos) {
                    parts.push_back(trim_copy(inner.substr(start)));
                    break;
                }
                parts.push_back(trim_copy(inner.substr(start, comma - start)));
                start = comma + 1;
            }
            if (parts.size() <= 1) {
                formatted_ports = "(" + inner + ")";
            } else {
                formatted_ports = "(\n";
                for (size_t i = 0; i < parts.size(); ++i) {
                    formatted_ports += "    " + parts[i];
                    if (i + 1 != parts.size())
                        formatted_ports += ",\n";
                }
                formatted_ports += "\n)";
            }
        }
    } else {
        formatted_ports = ports;
    }

    if (is_task)
        return "```\ntask " + name + formatted_ports + "\n```";
    const std::string ret = render_syntax_node_text(sm, *proto.returnType);
    return "```\nfunction " + ret + " " + name + formatted_ports + "\n```";
}

std::string uri_from_file_name(std::string_view file_name) {
    if (file_name.empty())
        return {};
    std::string file(file_name);
    if (file.starts_with("file://"))
        return file;
    return uri_from_path(file);
}

std::string uri_from_source_buffer(const slang::SourceManager& sm, slang::BufferID buffer) {
    // Prefer the buffer's full path over getFileName().  getFileName() reports
    // the "proximate" spelling slang computed when the buffer was cached, which
    // is relative to the server's working directory and is therefore only
    // resolvable while that directory stays put.  The full path is absolute,
    // and it stays available when proximate-path computation is disabled to
    // keep include lookups off the filesystem-metadata path.
    if (!buffer.valid())
        return {};
    const auto& full_path = sm.getFullPath(buffer);
    if (full_path.empty())
        return {};
    return uri_from_path(full_path);
}

std::string uri_from_source_location(const slang::SourceManager& sm,
                                     slang::SourceLocation location) {
    if (!location.valid())
        return {};

    // The current document is parsed from client text under a `line directive
    // that names its client URI.  Keep that exact spelling: features compare the
    // result against the document URI they were handed, and re-deriving it from
    // the path would silently rewrite a non-canonical client URI.  That name is
    // the one at the buffer's start: a `line the user wrote further down names
    // some other file, while the editor still means this one.  Predefine text
    // is the exception, as in cmake/slang/SourceManagerFileLine.cpp.
    const auto buffer = sm.getFullyExpandedLoc(location).buffer();
    const auto raw_name = sm.getRawFileName(buffer);
    auto file_name = sm.getFileName(raw_name.starts_with("<unnamed_buffer")
                                        ? location
                                        : slang::SourceLocation(buffer, 0));
    // slang v12 spells a `line name relative to the buffer's own full path
    // (`replace_filename`), so the URI arrives behind that file's directory.
    const auto directory = raw_name.substr(0, raw_name.find_last_of("/\\") + 1);
    if (file_name != raw_name && file_name.starts_with(directory))
        file_name.remove_prefix(directory.size());
    if (file_name.starts_with("file://"))
        return std::string(file_name);

    auto uri = uri_from_source_buffer(sm, buffer);
    if (!uri.empty())
        return uri;
    return uri_from_file_name(file_name);
}


SourceFileID SourceFileIdResolver::for_token(SyntaxIndex& index, const slang::SourceManager& sm,
                                             const slang::parsing::Token& token) {
    if (!token || !token.location().valid())
        return kInvalidSourceFileID;
    return for_location(index, sm, token.location());
}

SourceFileID SourceFileIdResolver::for_declaration_token(SyntaxIndex& index,
                                                         const slang::SourceManager& sm,
                                                         const slang::parsing::Token& token) {
    if (!token || !token.location().valid())
        return kInvalidSourceFileID;
    // A stored file_id is only meaningful next to the line/col stored with it,
    // so the two must share an origin policy:
    //
    //   declarations  token_pos_line1_col0() -> isMacroLoc     -> true origin
    //   references    token_pos()            -> isMacroArgLoc  -> call site
    //
    // A declaration written as a literal inside a macro body therefore belongs
    // to the file that *defined* the macro, matching where its line/col point.
    // Pairing an invocation-site file with a definition-site line/col names a
    // position that exists in neither file.  Use for_token() for reference
    // occurrences, which stay attributed to the call site.
    //
    // Shard scoping is unaffected either way: accepts() classifies raw token
    // locations through for_location() and never consults a stored file_id.
    return for_location(index, sm, token_true_origin_location(sm, token));
}

bool SourceFileIdResolver::accepts(SyntaxIndex& index, const slang::SourceManager& sm,
                                   const slang::parsing::Token& token) {
    if (only_uri_.empty())
        return true;
    if (!token || !token.location().valid())
        return false;
    return accepts(index, sm, token.location());
}

bool SourceFileIdResolver::accepts(SyntaxIndex& index, const slang::SourceManager& sm,
                                   slang::SourceLocation location) {
    if (only_uri_.empty())
        return true;
    // Interned lazily rather than in restrict_to_uri() so a build that never
    // asks does not push the scope URI into an otherwise empty file table.
    if (only_file_id_ == kInvalidSourceFileID)
        only_file_id_ = index.intern_source_file(only_uri_);
    return for_location(index, sm, location) == only_file_id_;
}

bool SourceFileIdResolver::wants_declaration(SyntaxIndex& index, const slang::SourceManager& sm,
                                             const slang::parsing::Token& name_token) {
    if (only_uri_.empty() || !mentions_provider_)
        return true;
    if (accepts(index, sm, name_token))
        return true;
    if (!mentioned_names_)
        mentioned_names_ = mentions_provider_();
    return mentioned_names_->contains(name_token.valueText());
}

SourceFileID SourceFileIdResolver::for_location(SyntaxIndex& index, const slang::SourceManager& sm,
                                                slang::SourceLocation location) {
    if (!location.valid())
        return kInvalidSourceFileID;

    const auto buffer_id = location.buffer().getId();
    if (auto it = by_buffer_.find(buffer_id); it != by_buffer_.end())
        return it->second;

    // Resolve through the expanded buffer before canonicalizing: macro
    // expansions each get their own buffer id but all expand within one file
    // buffer, so this is what keeps weakly_canonical() off the per-token path.
    const auto expanded_buffer = sm.getFullyExpandedLoc(location).buffer();
    if (auto it = by_expanded_buffer_.find(expanded_buffer.getId());
        it != by_expanded_buffer_.end()) {
        by_buffer_.emplace(buffer_id, it->second);
        return it->second;
    }

    auto uri = uri_from_source_location(sm, location);
    const auto file_id = uri.empty() ? kInvalidSourceFileID
                                     : index.intern_source_file(std::move(uri));
    by_buffer_.emplace(buffer_id, file_id);
    by_expanded_buffer_.emplace(expanded_buffer.getId(), file_id);
    return file_id;
}

void add_skipped_modules(const PortOrderReader& port_orders, SyntaxIndex& index,
                         SourceFileIdResolver& resolver, const slang::SourceManager& sm) {
    for (const auto& site : port_orders.skipped_modules()) {
        if (!resolver.accepts(index, sm, site.location))
            continue;
        SkippedModuleEntry entry{std::string(site.name),
                                 resolver.for_location(index, sm, site.location)};
        auto& known = index.skipped_modules;
        if (std::find(known.begin(), known.end(), entry) == known.end())
            known.push_back(std::move(entry));
    }
}

std::unordered_set<std::string_view> collect_mentioned_names(
    std::string_view source, const slang::syntax::SyntaxTree& tree) {
    std::unordered_set<std::string_view> names;
    // SystemVerilog source averages well under one distinct word per 16 bytes;
    // sizing here keeps the scan from rehashing on large files.
    names.reserve(source.size() / 16 + 16);

    auto is_body = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
    };
    for (size_t i = 0; i < source.size();) {
        // Escaped identifiers (\ up to whitespace) carry names that the plain
        // scan below would split apart, and slang reports them with the leading
        // backslash stripped.  Record that stripped spelling.
        if (source[i] == '\\') {
            const size_t start = ++i;
            while (i < source.size() && !std::isspace(static_cast<unsigned char>(source[i])))
                ++i;
            if (i > start)
                names.insert(source.substr(start, i - start));
            continue;
        }
        if (!std::isalpha(static_cast<unsigned char>(source[i])) && source[i] != '_') {
            ++i;
            continue;
        }
        const size_t start = i;
        while (i < source.size() && is_body(source[i]))
            ++i;
        names.insert(source.substr(start, i - start));
    }

    for (const auto* def : tree.getDefinedMacros()) {
        if (!def)
            continue;
        for (const auto& token : def->body) {
            if (token.kind == slang::parsing::TokenKind::Identifier)
                names.insert(token.valueText());
        }
    }
    return names;
}

std::string token_value_text(const slang::parsing::Token& token) {
    return token ? std::string(token.valueText()) : std::string{};
}

std::string port_direction(const slang::syntax::PortHeaderSyntax& header) {
    using namespace slang::syntax;
    if (const auto* variable = header.as_if<VariablePortHeaderSyntax>())
        return token_value_text(variable->direction).empty() ? "unknown" : token_value_text(variable->direction);
    if (const auto* net = header.as_if<NetPortHeaderSyntax>())
        return token_value_text(net->direction).empty() ? "unknown" : token_value_text(net->direction);
    return "unknown";
}

std::string interface_port_type_text(const slang::syntax::InterfacePortHeaderSyntax& header) {
    std::string text = token_value_text(header.nameOrKeyword);
    if (header.modport && header.modport->member)
        text += "." + token_value_text(header.modport->member);
    return text;
}

int syntax_end_line0(const slang::SourceManager& sm, const slang::syntax::SyntaxNode& node,
                     int fallback_line) {
    const auto end = node.sourceRange().end();
    if (!end.valid())
        return fallback_line;
    const auto line = sm.getFileLineNumber(end);
    return line > 0 ? static_cast<int>(line) - 1 : fallback_line;
}

slang::SourceLocation token_true_origin_location(const slang::SourceManager& sm,
                                                 const slang::parsing::Token& token) {
    if (!token || !token.location().valid())
        return {};
    return sm.isMacroLoc(token.location()) ? sm.getFullyOriginalLoc(token.location())
                                           : token.location();
}

std::pair<int, int> token_pos_line1_col0(const slang::SourceManager& sm,
                                         const slang::parsing::Token& token) {
    if (!token || !token.location().valid())
        return {0, 0};

    // A token written as a literal inside a macro body (e.g. the method name
    // in a UVM-style `` `define FOO(...) task get_next_item(); ... endtask ``)
    // has its own location point into the expansion buffer, which has no
    // lines to walk -- getLineNumber() answers 0.  Report where it was
    // actually written instead, matching location_from_token()'s live-AST
    // handling of the same case.
    const auto location = token_true_origin_location(sm, token);
    const auto line = sm.getFileLineNumber(location);
    // Stored columns are UTF-16, converted here while the buffer is still in
    // hand.  A shard keeps no source text, so a position recorded for a file
    // that is later closed can never be converted after the fact.
    return {line > 0 ? static_cast<int>(line) : 0, lsp_column(sm, location)};
}

std::pair<int, int> token_pos_line0_col0(const slang::SourceManager& sm,
                                         const slang::parsing::Token& token) {
    auto [line, col] = token_pos_line1_col0(sm, token);
    return {line > 0 ? line - 1 : 0, col};
}

std::pair<int, int> spelled_pos_line1_col0(const slang::SourceManager& sm,
                                           slang::SourceLocation loc, slang::BufferID buffer,
                                           bool is_end) {
    const auto expanded = [&](slang::SourceLocation l) {
        while (l.valid() && sm.isMacroLoc(l)) {
            const auto range = sm.getExpansionRange(l);
            l = is_end ? range.end() : range.start();
        }
        return l;
    };
    loc = expanded(loc);
    if (!loc.valid())
        return {0, 0};
    while (buffer.valid() && loc.buffer() != buffer) {
        const auto from = sm.getIncludedFrom(loc.buffer());
        if (!from.valid())
            return {0, 0};
        loc = expanded(from);
    }
    const auto line = sm.getFileLineNumber(loc);
    return {line > 0 ? static_cast<int>(line) : 0, lsp_column(sm, loc)};
}

std::pair<int, int> syntax_end_pos_line1_col0(const slang::SourceManager& sm,
                                              const slang::syntax::SyntaxNode& node) {
    const auto range = node.sourceRange();
    const auto start = sm.getFullyExpandedLoc(range.start());
    if (!start.valid())
        return {0, 0};
    return spelled_pos_line1_col0(sm, range.end(), start.buffer(), true);
}

bool syntax_fragment_edge_is_wordlike(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$' || c == '`';
}

bool syntax_needs_space_between_fragments(std::string_view previous, std::string_view next) {
    if (previous.empty() || next.empty())
        return false;

    const char prev = previous.back();
    const char curr = next.front();

    // Raw token rendering deliberately strips trivia so it can preserve macro
    // spelling and avoid SyntaxNode::toString() expansion artifacts.  Restore
    // just the separators needed for readable declaration text:
    //
    //   bit signed
    //   virtual interface axi_if
    //   logic [`WIDTH-1:0]
    //   struct packed { ... }
    if (syntax_fragment_edge_is_wordlike(prev) && syntax_fragment_edge_is_wordlike(curr))
        return true;
    if (syntax_fragment_edge_is_wordlike(prev) && (curr == '[' || curr == '{'))
        return true;
    if (prev == ',')
        return true;
    return false;
}

std::optional<std::string> source_text_for_syntax_range(const slang::SourceManager& sm,
                                                       slang::SourceRange range) {
    if (!range.start().valid() || !range.end().valid())
        return std::nullopt;
    if (range.start().buffer() != range.end().buffer())
        return std::nullopt;

    const auto source = sm.getSourceText(range.start().buffer());
    const size_t begin = range.start().offset();
    const size_t end = range.end().offset();
    if (begin > end || end > source.size())
        return std::nullopt;

    return std::string(source.substr(begin, end - begin));
}

static bool same_source_range(slang::SourceRange lhs, slang::SourceRange rhs) {
    return lhs.start() == rhs.start() && lhs.end() == rhs.end();
}

std::string render_syntax_token_text(const slang::SourceManager& sm,
                                     const slang::parsing::Token& token,
                                     std::optional<slang::SourceRange>& last_macro_range) {
    if (sm.isMacroLoc(token.location())) {
        const auto expansion_range = sm.getExpansionRange(token.location());

        // A single macro invocation can expand to several syntax tokens.  Emit
        // the invocation text once so hovers/index metadata show the user's
        // spelling, not repeated preprocessor expansion tokens.
        if (last_macro_range && same_source_range(*last_macro_range, expansion_range))
            return {};

        // Collapsing a repeated range is only correct once that range has
        // actually contributed its invocation text.  A nested macro expands into
        // a macro buffer whose range has no readable source text, and there the
        // tokens fall through to their raw text below -- so every one of them
        // must still be rendered.  Suppressing them regardless is what turned
        // UVM's `typedef uvm_component_registry #(T,`"S`") type_id` into the
        // truncated `uvm_component_registry lv_full_driver,`.
        if (auto text = source_text_for_syntax_range(sm, expansion_range)) {
            last_macro_range = expansion_range;
            return *text;
        }
        last_macro_range.reset();
    } else {
        last_macro_range.reset();
    }

    return std::string(token.rawText());
}

std::string render_syntax_node_text(const slang::SourceManager& sm,
                                    const slang::syntax::SyntaxNode& node) {
    std::string text;
    std::optional<slang::SourceRange> last_macro_range;
    for (auto it = node.tokens_begin(); it != node.tokens_end(); ++it) {
        const auto token = *it;
        if (!token || token.isMissing())
            continue;

        const auto fragment = render_syntax_token_text(sm, token, last_macro_range);
        if (fragment.empty())
            continue;

        if (syntax_needs_space_between_fragments(text, fragment))
            text += ' ';
        text += fragment;
    }
    return trim_copy(std::move(text));
}

std::string render_syntax_node_text_expanded(const slang::SourceManager& sm,
                                             const slang::syntax::SyntaxNode& node) {
    (void)sm;
    std::string text;
    for (auto it = node.tokens_begin(); it != node.tokens_end(); ++it) {
        const auto token = *it;
        if (!token || token.isMissing())
            continue;
        const std::string fragment(token.rawText());
        if (fragment.empty())
            continue;
        if (syntax_needs_space_between_fragments(text, fragment))
            text += ' ';
        text += fragment;
    }
    return trim_copy(std::move(text));
}

std::string render_declaration_type_text(const slang::SourceManager& sm,
                                         const slang::syntax::SyntaxNode& node) {
    auto text = render_syntax_node_text(sm, node);
    // Cheap gate first: this runs for every declaration in every shard, and
    // isMacroLoc() is a locked buffer lookup.  A declaration a macro body
    // created always renders as the invocation, which starts with a backtick,
    // so only those few need the exact check.
    if (text.empty() || text.front() != '`')
        return text;
    const auto first = node.getFirstToken();
    if (first && first.location().valid() && sm.isMacroLoc(first.location()))
        return render_syntax_node_text_expanded(sm, node);
    return text;
}

std::string base_class_lookup_name(std::string_view base_class) {
    auto name = base_class.substr(0, base_class.find('#'));
    if (const auto scope = name.rfind("::"); scope != std::string_view::npos)
        name = name.substr(scope + 2);
    return trim_copy(std::string(name));
}

void index_class_params(const slang::syntax::ClassDeclarationSyntax& cls,
                        const slang::SourceManager& sm, ClassEntry& entry) {
    using namespace slang::syntax;
    if (cls.parameters) {
        for (const auto* param_base : cls.parameters->declarations) {
            if (const auto* type_param =
                    param_base ? param_base->as_if<TypeParameterDeclarationSyntax>() : nullptr) {
                for (const auto* decl : type_param->declarators)
                    if (decl)
                        entry.params.push_back(
                            {token_value_text(decl->name),
                             decl->assignment
                                 ? render_syntax_node_text(sm, *decl->assignment->type)
                                 : std::string{}});
            } else if (const auto* param =
                           param_base ? param_base->as_if<ParameterDeclarationSyntax>() : nullptr) {
                for (const auto* decl : param->declarators)
                    if (decl)
                        entry.params.push_back(
                            {token_value_text(decl->name),
                             decl->initializer
                                 ? render_syntax_node_text(sm, *decl->initializer->expr)
                                 : std::string{}});
            }
        }
    }
    if (cls.implementsClause)
        for (const auto* name : cls.implementsClause->interfaces)
            if (name)
                entry.implements.push_back(
                    base_class_lookup_name(render_syntax_node_text(sm, *name)));
    if (!cls.extendsClause)
        return;
    const NameSyntax* base = cls.extendsClause->baseName;
    if (const auto* scoped = base->as_if<ScopedNameSyntax>())
        base = scoped->right;
    const auto* class_name = base->as_if<ClassNameSyntax>();
    if (!class_name)
        return;
    for (const auto* arg : class_name->parameters->parameters) {
        if (const auto* ordered = arg ? arg->as_if<OrderedParamAssignmentSyntax>() : nullptr)
            entry.base_args.push_back({{}, render_syntax_node_text(sm, *ordered->expr)});
        else if (const auto* named = arg ? arg->as_if<NamedParamAssignmentSyntax>() : nullptr)
            entry.base_args.push_back(
                {token_value_text(named->name),
                 named->expr ? render_syntax_node_text(sm, *named->expr) : std::string{}});
    }
}

std::string symbol_canonical(std::string_view kind, std::string_view scope, std::string_view name) {
    std::string result;
    if (scope.empty()) {
        result.reserve(kind.size() + 2 + name.size());
        result = kind;
        result += "::";
        result += name;
    } else {
        result.reserve(kind.size() + 2 + scope.size() + 2 + name.size());
        result = kind;
        result += "::";
        result += scope;
        result += "::";
        result += name;
    }
    return result;
}

bool is_module_value_kind(std::string_view kind) {
    return kind == "variable" || kind == "net" || kind == "parameter" || kind == "localparam" ||
           kind == "port" || kind == "genvar";
}


std::string simple_identifier_from_expr(const slang::syntax::ExpressionSyntax* expr) {
    if (!expr)
        return {};
    if (const auto* ident = expr->as_if<IdentifierNameSyntax>())
        return std::string(ident->identifier.valueText());
    return {};
}

std::string simple_identifier_from_expr(const slang::syntax::PropertyExprSyntax* expr) {
    if (!expr)
        return {};
    if (const auto* prop = expr->as_if<SimplePropertyExprSyntax>()) {
        if (const auto* seq = prop->expr->as_if<SimpleSequenceExprSyntax>())
            return simple_identifier_from_expr(seq->expr);
    }
    return {};
}

std::string canonical_type_name_from_text(std::string_view type) {
    // Keep this deliberately syntactic and cheap.  The index cannot rely on a
    // full semantic type checker for closed files, so for member references we
    // recover the last identifier-ish component from declarations such as:
    //
    //   packet_t pkt;
    //   pkg::packet_t pkt;
    //   logic [7:0] not_a_struct;
    //
    // Built-in scalar types will simply fail to match any typedef field map.
    //
    // A parameter list, e.g. `Container #(byte, byte)`, must not shift the
    // trailing-run scan onto the last parameter -- the class name is what
    // precedes `#(`, not what happens to sit at the end of the text.
    //
    // An array dimension is dropped for the same reason: `el_t [0:3]` names
    // `el_t`, but the trailing-run scan would otherwise return `3`, so
    // `arr[0].field` could not find the element type that declares `field`.
    // Both cut points are found in one scan to keep this off the index's
    // hot path -- it runs once per indexed value declaration.
    if (const auto cut = type.find_first_of("#["); cut != std::string_view::npos)
        type = type.substr(0, cut);

    size_t end = type.size();
    while (end > 0 && !syntax_fragment_edge_is_wordlike(type[end - 1]))
        --end;
    size_t begin = end;
    while (begin > 0 && syntax_fragment_edge_is_wordlike(type[begin - 1]))
        --begin;
    return std::string(type.substr(begin, end - begin));
}

std::string base_type_identifier(std::string_view type) {
    const auto trim = [](std::string_view text) {
        while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
            text.remove_prefix(1);
        while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
            text.remove_suffix(1);
        return text;
    };

    // A parameter override is dropped first: `virtual bus_if #(.W_ADDR(8))`
    // carries a dot inside it, which would otherwise read as a modport suffix.
    if (const auto hash = type.find('#'); hash != std::string_view::npos)
        type = type.substr(0, hash);
    type = trim(type);

    // `virtual bus_if` / `virtual interface bus_if`: the keywords belong to the
    // handle, not to the type it points at.
    for (const std::string_view keyword : {"virtual", "interface"}) {
        if (type.size() > keyword.size() && type.compare(0, keyword.size(), keyword) == 0 &&
            std::isspace(static_cast<unsigned char>(type[keyword.size()]))) {
            type.remove_prefix(keyword.size());
            type = trim(type);
        }
    }

    // A package qualifier has to go before the leading-identifier scan, which
    // would otherwise stop at the package name.
    if (const auto scope = type.rfind("::"); scope != std::string_view::npos)
        type = type.substr(scope + 2);
    type = trim(type);

    size_t end = 0;
    while (end < type.size() && syntax_fragment_edge_is_wordlike(type[end]))
        ++end;
    return std::string(type.substr(0, end));
}

std::vector<std::string> collect_include_dependency_uris(const slang::SourceManager& sm,
                                                         const std::string& owning_uri) {
    std::unordered_set<std::string> seen;
    std::vector<std::string> result;

    // Every buffer path below is compared through uri_from_path(), which always
    // resolves symlinks and short (8.3) names.  owning_uri is whatever spelling
    // the client sent, so comparing it as-is fails on any filesystem where that
    // spelling differs from the resolved one (macOS's /tmp -> /private/tmp,
    // Windows short names) — the search below would never find its own root
    // buffer and silently report this file has no dependencies at all.
    const std::string normalized_owning_uri = uri_from_path(path_from_file_uri(owning_uri));

    // Find the owning file's BufferID so we can distinguish its real `include
    // children from open-buffer overlays that were pre-loaded into the same
    // SourceManager.  Overlays are injected via assignText() with no
    // includedFrom, making them indistinguishable from root files without this
    // anchor check.
    slang::BufferID owning_buffer;
    for (auto buffer : sm.getAllBuffers()) {
        const auto& full_path = sm.getFullPath(buffer);
        if (!full_path.empty() && uri_from_path(full_path) == normalized_owning_uri) {
            owning_buffer = buffer;
            break;
        }
    }
    if (!owning_buffer.valid())
        return result;

    // For each buffer, walk the includedFrom chain to its root.  Only buffers
    // whose chain roots at owning_buffer are genuine `include dependencies.
    // Buffers with no includedFrom (overlays, unrelated roots) are skipped.
    for (auto buffer : sm.getAllBuffers()) {
        const auto loc = sm.getIncludedFrom(buffer);
        if (!loc.valid())
            continue;  // root buffer — owning file or a pre-loaded overlay

        // Walk to the root of the include chain.
        slang::BufferID current = buffer;
        while (true) {
            const auto parent = sm.getIncludedFrom(current);
            if (!parent.valid())
                break;
            // A macro can write the `include; the file its use is in includes.
            current = sm.getFullyExpandedLoc(parent).buffer();
        }
        if (current != owning_buffer)
            continue;  // rooted at an overlay, not the owning file

        const auto& full_path = sm.getFullPath(buffer);
        if (full_path.empty())
            continue;
        const auto uri = uri_from_path(full_path);
        if (uri == normalized_owning_uri)
            continue;
        if (seen.insert(uri).second)
            result.push_back(uri);
    }

    return result;
}

namespace {

std::string canonical_type_name_for_references(std::string_view type) {
    // Keep macro-spelled type tokens intact for both closed-file and dynamic
    // indexes.  This is still textual canonicalization, not macro expansion,
    // but both indexing paths now use one wordlike definition so live-buffer
    // references cannot disagree with project shards only because a type was
    // written as `PACKET_T.
    size_t end = type.size();
    while (end > 0 && !syntax_fragment_edge_is_wordlike(type[end - 1]))
        --end;
    size_t begin = end;
    while (begin > 0 && syntax_fragment_edge_is_wordlike(type[begin - 1]))
        --begin;
    return std::string(type.substr(begin, end - begin));
}

slang::parsing::Token last_identifier_token(const SyntaxNode& node) {
    slang::parsing::Token result;
    for (auto it = node.tokens_begin(); it != node.tokens_end(); ++it) {
        const auto token = *it;
        if (token && token.kind == slang::parsing::TokenKind::Identifier)
            result = token;
    }
    return result;
}

enum class SubroutineOwnerKind {
    Unit,
    Module,
    Interface,
    Program,
    Package,
    Class,
    Checker,
};

std::string_view subroutine_owner_key(SubroutineOwnerKind kind) {
    switch (kind) {
    case SubroutineOwnerKind::Unit:
        return "unit";
    case SubroutineOwnerKind::Module:
        return "module";
    case SubroutineOwnerKind::Interface:
        return "interface";
    case SubroutineOwnerKind::Program:
        return "program";
    case SubroutineOwnerKind::Package:
        return "package";
    case SubroutineOwnerKind::Class:
        return "class";
    case SubroutineOwnerKind::Checker:
        return "checker";
    }
    return "unit";
}

std::string_view subroutine_symbol_kind(SubroutineOwnerKind owner_kind) {
    switch (owner_kind) {
    case SubroutineOwnerKind::Module:
        return "module_subroutine";
    case SubroutineOwnerKind::Interface:
        return "interface_subroutine";
    case SubroutineOwnerKind::Program:
        return "program_subroutine";
    case SubroutineOwnerKind::Package:
        return "package_subroutine";
    case SubroutineOwnerKind::Class:
        return "class_method";
    case SubroutineOwnerKind::Checker:
        return "checker_subroutine";
    case SubroutineOwnerKind::Unit:
        return "unit_subroutine";
    }
    return "unit_subroutine";
}

std::string subroutine_symbol_id(SubroutineOwnerKind owner_kind, std::string_view owner_name,
                                 std::string_view name) {
    const auto kind = subroutine_symbol_kind(owner_kind);
    if (owner_kind == SubroutineOwnerKind::Unit)
        return symbol_canonical(std::string(kind), {}, std::string(name));
    return symbol_canonical(std::string(kind), std::string(owner_name), std::string(name));
}

std::string subroutine_scope_key(SubroutineOwnerKind owner_kind, std::string_view owner_name,
                                 std::string_view name) {
    return std::string(subroutine_owner_key(owner_kind)) + "\n" + std::string(owner_name) +
           "\n" + std::string(name);
}

std::string final_name_from_qualified_name(std::string_view qualified_name) {
    const size_t last_scope = qualified_name.rfind("::");
    if (last_scope == std::string_view::npos)
        return std::string(qualified_name);
    return std::string(qualified_name.substr(last_scope + 2));
}

std::pair<int, int> token_pos(const slang::SourceManager& sm, const slang::parsing::Token& token) {
    if (!token || !token.location().valid())
        return {0, 0};
    // A macro argument lives in its own expansion buffer, which has no lines for
    // getColumnNumber() to walk back through.  Report where the user wrote it.
    const auto location = sm.isMacroArgLoc(token.location())
                              ? sm.getFullyOriginalLoc(token.location())
                              : token.location();
    const auto line = sm.getFileLineNumber(location);
    return {line > 0 ? static_cast<int>(line) : 0, lsp_column(sm, location)};
}

void add_reference_entry(SyntaxIndex& index, std::string name, SourceFileID file_id,
                         std::string canonical_id, int line, int col,
                         RefForm form = RefForm::Plain) {
    if (name.empty())
        return;
    // UTF-16 units, to match `col`.  `name.size()` is a byte count and would
    // overshoot the moment an identifier is not ASCII, which an escaped
    // identifier is free to be.
    const auto end_col = col + lsp_column_width(name);
    index.references.push_back(ReferenceEntry{
        .name = std::move(name),
        .file_id = file_id,
        .symbol_id = SymbolID::from_canonical(canonical_id),
        .symbol_debug = std::move(canonical_id),
        .line = line,
        .col = col,
        .end_col = end_col,
        .form = form,
    });
}

/// Identity of a token within the compilation: (buffer, offset).
uint64_t source_token_key(const slang::parsing::Token& token) {
    return (static_cast<uint64_t>(token.location().buffer().getId()) << 32) |
           static_cast<uint64_t>(token.location().offset());
}

/// Step @p i back over a `[...]` select that ends at it, and the blanks before
/// the select.  No-op when no `]` ends there; false when the brackets do not
/// balance.
bool skip_select_backward(std::string_view source, size_t& i) {
    if (i == 0 || source[i - 1] != ']')
        return true;
    size_t depth = 0;
    size_t j = i;
    while (j > 0) {
        const char c = source[j - 1];
        if (c == ']')
            ++depth;
        else if (c == '[' && --depth == 0) {
            --j;
            break;
        }
        --j;
    }
    if (depth != 0)
        return false;
    i = j;
    while (i > 0 && std::isspace(static_cast<unsigned char>(source[i - 1])))
        --i;
    return true;
}

} // namespace


void collect_combined_occurrences(const slang::syntax::SyntaxTree& tree,
                                  const slang::syntax::SyntaxNode& root, SyntaxIndex& index,
                                  const slang::SourceManager& sm,
                                  std::string_view restrict_to_uri,
                                  const std::unordered_set<std::string_view>* mentioned_names) {
    // === Single shared SourceFileIdResolver ===
    SourceFileIdResolver file_ids;
    if (!restrict_to_uri.empty())
        file_ids.restrict_to_uri(std::string(restrict_to_uri));

    // === Lookup tables ===
    std::unordered_set<std::string> module_values;
    std::unordered_map<std::string, std::string> module_value_types;
    std::unordered_set<std::string> package_values;
    std::unordered_set<std::string> class_fields;
    std::unordered_map<std::string, std::string> unique_class_scopes;
    std::unordered_set<std::string> ambiguous_class_names;
    // Field -> canonical type of that field, so a receiver that is itself a
    // member access (`o.a` in `o.a.f`) can be resolved one hop at a time.  A map
    // rather than a second container: `contains()` reads the same either way, so
    // the only cost over the old set is the value strings.
    std::unordered_map<std::string, std::string> typedef_fields;
    std::unordered_map<std::string, std::string> unique_typedef_scopes;
    std::unordered_set<std::string> ambiguous_typedef_names;
    std::unordered_map<std::string, std::string> unique_enum_member_ids;
    std::unordered_set<std::string> ambiguous_enum_members;
    std::unordered_map<std::string, std::string> unique_type_ids;
    std::unordered_set<std::string> ambiguous_type_names;
    std::unordered_map<std::string, std::string> package_type_ids;
    std::unordered_map<std::string, SourceFileID> declared_subroutines;

    // Every table below is keyed on a name that some token in scope spells, so a
    // declaration the scoped file never mentions can never be looked up.  Header
    // declarations dominate that set: dropping them here is what keeps a header
    // shared by N files from costing N table builds over its whole contents.
    auto mentioned = [&](const std::string& name) {
        return !mentioned_names || mentioned_names->contains(name);
    };

    // Sized up front: an `include`d header contributes its declarations to every
    // shard that includes it, so a widely shared header makes these tables tens
    // of thousands of entries and the incremental rehashing shows up in profile.
    // Under a mention filter no more entries can survive than there are distinct
    // words in scope, and reserving the unfiltered count would allocate buckets
    // for the header contents the filter is there to drop.
    const size_t value_table_hint =
        mentioned_names ? std::min(index.values.size(), mentioned_names->size())
                        : index.values.size();
    module_values.reserve(value_table_hint);
    module_value_types.reserve(value_table_hint);
    for (const auto& value : index.values) {
        if (value.parent_scope.empty())
            continue;
        if (!mentioned(value.name))
            continue;
        if (index.package_names.contains(value.parent_scope)) {
            package_values.insert(value.parent_scope + "\n" + value.name);
            continue;
        }
        if (is_module_value_kind(value.kind)) {
            const auto key = value.parent_scope + "\n" + value.name;
            module_values.insert(key);
            module_value_types[key] = canonical_type_name_for_references(value.type);
        }
    }

    for (const auto& cls : index.classes) {
        const std::string class_scope =
            cls.parent_scope.empty() ? cls.name : cls.parent_scope + "::" + cls.name;
        const auto class_id = symbol_canonical("class", cls.parent_scope, cls.name);
        if (!cls.parent_scope.empty() && index.package_names.contains(cls.parent_scope)) {
            package_type_ids.try_emplace(cls.parent_scope + "\n" + cls.name, class_id);
        } else if (!ambiguous_type_names.contains(cls.name) &&
                   !unique_type_ids.try_emplace(cls.name, class_id).second) {
            unique_type_ids.erase(cls.name);
            ambiguous_type_names.insert(cls.name);
        }
        // A member access spells the receiver's declared type bare (`Packet p;`),
        // but class_fields is keyed by the scoped name a declaration carries
        // (`pkt_pkg::Packet`).  Keep the bare→scoped mapping so `p.data` can be
        // matched to the same SymbolID the declaration emits.
        if (!ambiguous_class_names.contains(cls.name) &&
            !unique_class_scopes.try_emplace(cls.name, class_scope).second) {
            unique_class_scopes.erase(cls.name);
            ambiguous_class_names.insert(cls.name);
        }
        for (const auto& field : cls.fields)
            class_fields.insert(class_scope + "\n" + field.name);
    }

    for (const auto& td : index.typedefs) {
        const auto typedef_id = symbol_canonical("typedef", td.parent_scope, td.name);
        if (!td.parent_scope.empty() && index.package_names.contains(td.parent_scope)) {
            package_type_ids.try_emplace(td.parent_scope + "\n" + td.name, typedef_id);
        } else if (!ambiguous_type_names.contains(td.name) &&
                   !unique_type_ids.try_emplace(td.name, typedef_id).second) {
            unique_type_ids.erase(td.name);
            ambiguous_type_names.insert(td.name);
        }
        const auto typedef_scope =
            td.parent_scope.empty() ? td.name : td.parent_scope + "::" + td.name;
        if (!ambiguous_typedef_names.contains(td.name) &&
            !unique_typedef_scopes.try_emplace(td.name, typedef_scope).second) {
            unique_typedef_scopes.erase(td.name);
            ambiguous_typedef_names.insert(td.name);
        }
        for (const auto& field : td.fields) {
            // Only a field that can itself be a receiver needs its type kept:
            // the chain walk follows a hop only into a typedef this shard knows.
            // Scalar fields (`logic [3:0]`) are the overwhelming majority and
            // store nothing, so the map stays close in size to the set it
            // replaced -- on OpenTitan this is the difference between +26 MB and
            // +3 MB of maxRSS.
            auto field_type = canonical_type_name_for_references(field.type);
            if (!index.typedef_by_name.contains(field_type))
                field_type.clear();
            typedef_fields.emplace(typedef_scope + "\n" + field.name, std::move(field_type));
        }
        if (td.is_enum) {
            for (const auto& member : td.enum_members) {
                const auto member_id = symbol_canonical("enum_member", typedef_scope, member.name);
                if (!ambiguous_enum_members.contains(member.name) &&
                    !unique_enum_member_ids.try_emplace(member.name, member_id).second) {
                    unique_enum_member_ids.erase(member.name);
                    ambiguous_enum_members.insert(member.name);
                }
            }
        }
    }

    // Tokens already recorded as the port half of an implicit `.p,` connection.
    // The instantiation handler reaches such a token before visitToken()'s
    // generic fallback does -- handle() runs its own body, then visitDefault()
    // descends to the token -- so the second, enclosing-module occurrence for
    // the same token can be recognised here rather than by a separate pass.
    std::unordered_set<uint64_t> implicit_port_connection_tokens;

    auto add_reference = [&](const slang::parsing::Token& token, std::string canonical_id,
                             RefForm form = RefForm::Plain) {
        if (!token || token.kind != slang::parsing::TokenKind::Identifier ||
            !token.location().valid())
            return;
        // Occurrences from an `include`d header belong to that header's shard.
        if (!file_ids.accepts(index, sm, token))
            return;
        const uint64_t key = source_token_key(token);
        if (form == RefForm::ImplicitPortName)
            implicit_port_connection_tokens.insert(key);
        else if (implicit_port_connection_tokens.contains(key))
            form = RefForm::ImplicitPortValue;
        const auto [line, col] = token_pos(sm, token);
        add_reference_entry(index, std::string(token.valueText()),
                            file_ids.for_token(index, sm, token),
                            std::move(canonical_id), line, col, form);
    };

    auto module_owner_kind = [](SyntaxKind kind) -> SubroutineOwnerKind {
        if (kind == SyntaxKind::PackageDeclaration)
            return SubroutineOwnerKind::Package;
        if (kind == SyntaxKind::InterfaceDeclaration)
            return SubroutineOwnerKind::Interface;
        if (kind == SyntaxKind::ProgramDeclaration)
            return SubroutineOwnerKind::Program;
        return SubroutineOwnerKind::Module;
    };

    auto resolve_subroutine_owner_from_qualified_name =
        [&](std::string_view qualified_name,
            SubroutineOwnerKind fallback_kind,
            std::string_view fallback_name) -> std::pair<SubroutineOwnerKind, std::string> {
        const size_t last_scope = qualified_name.rfind("::");
        if (last_scope == std::string_view::npos)
            return {fallback_kind, std::string(fallback_name)};
        const std::string owner(qualified_name.substr(0, last_scope));
        if (index.package_names.contains(owner))
            return {SubroutineOwnerKind::Package, owner};
        return {SubroutineOwnerKind::Class, owner};
    };

    // Subroutine declarations are collected by the main CombinedVisitor below.
    // Calls that appear before their declaration are stored as deferred
    // invocations and resolved after the visitor finishes, so we no longer need
    // a separate full-tree SubroutineDeclarationCollector pre-pass here.

    // === Declaration reference injection ===
    for (const auto& module : index.modules) {
        if (!module.name.empty() && module.line > 0)
            add_reference_entry(index, module.name, module.file_id,
                                symbol_canonical("module", {}, module.name), module.line,
                                module.col);
        for (const auto& port : module.ports) {
            if (port.name.empty() || port.line <= 0)
                continue;
            const bool is_parameter =
                port.direction == "parameter" || port.direction == "localparam";
            add_reference_entry(index, port.name, port.file_id,
                                symbol_canonical(is_parameter ? "module_param" : "module_port",
                                                 module.name, port.name),
                                port.line, port.col);
        }
    }

    for (const auto& value : index.values) {
        if (value.name.empty() || value.parent_scope.empty() || !is_module_value_kind(value.kind) ||
            value.line <= 0 || index.package_names.contains(value.parent_scope))
            continue;
        // A declaration inside a named generate block belongs to the block, not
        // to the module: `dut.g_lane[0].acc` and a module-level `acc` are
        // different objects, and giving them one identity is what merged them.
        // Uses inside the block already carry `<module>.<label>`, and that is
        // also how another file spells the path.
        const auto scope = value.generate_label.empty()
                               ? value.parent_scope
                               : value.parent_scope + "." + value.generate_label;
        add_reference_entry(index, value.name, value.file_id,
                            symbol_canonical("module_signal", scope, value.name), value.line,
                            value.col);
    }
    for (const auto& value : index.values) {
        if (value.name.empty() || value.parent_scope.empty() ||
            !index.package_names.contains(value.parent_scope) || value.line <= 0)
            continue;
        add_reference_entry(index, value.name, value.file_id,
                            symbol_canonical("package_value", value.parent_scope, value.name),
                            value.line, value.col);
    }
    for (const auto& cls : index.classes) {
        if (cls.name.empty() || cls.line <= 0)
            continue;
        const auto class_scope =
            cls.parent_scope.empty() ? cls.name : cls.parent_scope + "::" + cls.name;
        add_reference_entry(index, cls.name, cls.file_id,
                            symbol_canonical("class", cls.parent_scope, cls.name), cls.line,
                            cls.col);
        for (const auto& field : cls.fields) {
            if (field.name.empty() || field.line <= 0)
                continue;
            add_reference_entry(index, field.name, field.file_id,
                                symbol_canonical("class_field", class_scope, field.name),
                                field.line, field.col);
        }
    }
    for (const auto& td : index.typedefs) {
        if (td.name.empty() || td.line <= 0)
            continue;
        const auto typedef_scope =
            td.parent_scope.empty() ? td.name : td.parent_scope + "::" + td.name;
        add_reference_entry(index, td.name, td.file_id,
                            symbol_canonical("typedef", td.parent_scope, td.name), td.line,
                            td.col);
        for (const auto& field : td.fields) {
            if (field.name.empty() || field.line <= 0)
                continue;
            add_reference_entry(index, field.name, field.file_id,
                                symbol_canonical("typedef_field", typedef_scope, field.name),
                                field.line, field.col);
        }
        for (const auto& member : td.enum_members) {
            if (member.name.empty() || member.line <= 0)
                continue;
            add_reference_entry(index, member.name, member.file_id,
                                symbol_canonical("enum_member", typedef_scope, member.name),
                                member.line, member.col);
        }
    }

    // === Macro preamble ===
    auto add_macro_ref = [&](std::string name, SourceFileID file_id, int line, int col) {
        if (name.empty())
            return;
        index.references.push_back(ReferenceEntry{
            .name = name,
            .file_id = file_id,
            .symbol_id = SymbolID::from_canonical("macro::" + name),
            .symbol_debug = "macro::" + name,
            .line = line,
            .col = col,
            .end_col = col + (int)name.size(),
        });
    };

    // Macro declarations from the preprocessor table (not a tree walk): the
    // ones defined at the end, then redefined or `undef'd ones a usage expanded.
    std::vector<const DefineDirectiveSyntax*> defines(tree.getDefinedMacros().begin(),
                                                      tree.getDefinedMacros().end());
    std::unordered_set<const DefineDirectiveSyntax*> seen_defines(defines.begin(), defines.end());
    for (const auto& ref : tree.getMacroRefs()) {
        if (seen_defines.insert(ref.definition).second)
            defines.push_back(ref.definition);
    }
    for (const auto* def : defines) {
        if (!def || !def->name || !def->name.location().valid() ||
            !sm.isFileLoc(def->name.location()))
            continue;
        // A macro defined in an `include`d header is visible in every tree that
        // includes it; without this it would be recorded once per includer.
        if (!file_ids.accepts(index, sm, def->name))
            continue;
        const auto [line, col] = token_pos_line1_col0(sm, def->name);
        add_macro_ref(std::string(def->name.valueText()), file_ids.for_token(index, sm, def->name),
                      line, col);
    }

    // Usages and `undef's, under the macro slang expanded: one that expands to
    // nothing, or whose first token comes from another macro, leaves no token
    // of its own to find in the tree.
    for (const auto& ref : tree.getMacroRefs()) {
        const auto token = ref.syntax->kind == SyntaxKind::UndefDirective
                               ? ref.syntax->as<UndefDirectiveSyntax>().name
                               : ref.syntax->as<MacroUsageSyntax>().directive;
        if (!ref.definition || !token.location().valid() || !file_ids.accepts(index, sm, token))
            continue;
        const auto [line, col] = token_pos_line1_col0(sm, token);
        add_macro_ref(std::string(ref.definition->name.valueText()),
                      file_ids.for_token(index, sm, token), line,
                      col + (token.rawText().starts_with('`') ? 1 : 0));
    }

    // Usages written inside a usage's arguments, which getMacroRefs() leaves
    // out.  Recorded under the name written, as a top-level usage of it is,
    // when the tree defines it at all: `` `OUTER(`INNER) `` expands the `define
    // of INNER in effect at `OUTER, which has INNER's name.
    std::unordered_set<std::string_view> defined_names;
    for (const auto* def : defines) {
        if (def)
            defined_names.insert(def->name.valueText());
    }
    for (const auto& ref : tree.getMacroRefs()) {
        if (ref.syntax->kind != SyntaxKind::MacroUsage)
            continue;
        for_each_macro_usage_in_arguments(
            ref.syntax->as<MacroUsageSyntax>(), [&](slang::parsing::Token token) {
                const auto name = token.valueText().substr(1);
                if (!defined_names.contains(name) || !token.location().valid() ||
                    !sm.isFileLoc(token.location()) || !file_ids.accepts(index, sm, token))
                    return;
                const auto [line, col] = token_pos_line1_col0(sm, token);
                add_macro_ref(std::string(name), file_ids.for_token(index, sm, token), line,
                              col + 1);
            });
    }

    // === Combined visitor ===
    struct CombinedVisitor : SyntaxVisitor<CombinedVisitor> {
        SyntaxIndex& index;
        const slang::SourceManager& sm;
        decltype(add_reference)& add_ref;
        const std::unordered_set<std::string>& module_values;
        const std::unordered_map<std::string, std::string>& module_value_types;
        // Request-local declaration types discovered during this combined tree
        // walk.  Declarations-depth project indexes intentionally skip block
        // locals to keep background indexing cheap, but reference classification
        // still needs simple local object types for member calls such as:
        //
        //     Packet p;
        //     p.req_data();
        //
        // Store them here instead of promoting every local variable into the
        // persistent SyntaxIndex value table.
        std::unordered_map<std::string, std::string> walked_value_types;
        // "<module>\n<receiver>" -> interface named by that port or instance.
        // Built on first member access this shard cannot explain otherwise.
        std::unordered_map<std::string, std::string> interface_receivers;
        bool interface_receivers_ready{false};
        // "<module>.<label>\n<name>" for declarations inside a named generate
        // block, so a use written outside the block can be classified.
        std::unordered_set<std::string> generate_block_members;
        // Modules whose generate blocks were collected ahead of the walk
        // reaching them, for a use written above the block it names.
        std::unordered_set<std::string> prescanned_generate_modules;
        const ModuleDeclarationSyntax* current_module_node{nullptr};
        const std::unordered_set<std::string>& package_values;
        const std::unordered_set<std::string>& class_fields;
        const std::unordered_map<std::string, std::string>& unique_class_scopes;
        const std::unordered_map<std::string, std::string>& typedef_fields;
        const std::unordered_map<std::string, std::string>& unique_typedef_scopes;
        const std::unordered_map<std::string, std::string>& unique_enum_member_ids;
        const std::unordered_map<std::string, std::string>& unique_type_ids;
        const std::unordered_map<std::string, std::string>& package_type_ids;
        std::unordered_map<std::string, SourceFileID>& declared_subroutines;
        const decltype(module_owner_kind)& module_kind_fn;
        const decltype(resolve_subroutine_owner_from_qualified_name)& resolve_subroutine_owner;
        std::string current_module;
        SubroutineOwnerKind current_module_kind{SubroutineOwnerKind::Module};
        std::string current_package;
        std::string current_class;
        // Same class, spelled the way a member-access alias spells it: bare, no
        // package prefix.  See the `class_member::` alias in visitToken().
        std::string current_class_bare;
        bool current_class_has_base{false};
        // Bare name of the class this one extends, so `super.method()` can be
        // attributed to the class that declares the method rather than left as
        // an unresolved name.
        std::string current_class_base;
        // class_declares_member() of the classes asked about, by current_class.
        mutable std::unordered_map<std::string, std::unordered_set<std::string>> members_of_class;
        // Names declared inside the subroutine currently being walked.  A bare
        // identifier in a class body can only be an inherited member if it is
        // not one of these.
        std::unordered_set<std::string> subroutine_locals;
        bool in_subroutine_{false};
        // Walking an out-of-block method body (`function void cfg::set(...)`).
        bool in_out_of_block_{false};
        // Declared type of a receiver written inside a class, so `it.addr` and
        // `t.op` resolve like a module-scope `p.data` instead of decaying to
        // `name:`: formals and locals of the subroutine being walked, and the
        // properties of each class ("<bare class>\n<name>").
        std::unordered_map<std::string, std::string> subroutine_value_types;
        std::unordered_map<std::string, std::string> class_property_types;
        // The identifier a NamedTypeSyntax spells, while that type is walked.
        // A type position never names a class field, even one sharing the
        // name: `typedef agent agent_t; agent_t agent;`.
        std::optional<uint64_t> type_name_token_;

        // Declarations written inside a generate block are separate signals from
        // module-level ones that share the name:
        //
        //     logic [7:0] dout;                     // module_signal::top::dout
        //     for (...) begin : g_lanes
        //         logic [7:0] dout;                 // module_signal::top.g_lanes::dout
        //
        // Without the block in the identity, references and rename merge the two
        // and renaming the outer signal rewrites the inner one.
        // A subroutine body and a begin/end block shadow the enclosing module the
        // same way a generate block does:
        //
        //     logic [7:0] count;                                 // module_signal::top::count
        //     function automatic f(input logic [7:0] count);     // top.f::count
        //     always_comb begin : proc                           //
        //         logic [7:0] count;                             // top.proc::count
        //
        // Without a distinct identity, references and rename merge all three and
        // renaming the module signal rewrites the other two.
        // Heterogeneous lookup: generate_scope_for() runs for every identifier
        // token in the file, and a plain unordered_set<std::string> would build
        // a temporary std::string per scope level per token.
        struct TransparentStringHash {
            using is_transparent = void;
            size_t operator()(std::string_view text) const {
                return std::hash<std::string_view>{}(text);
            }
        };

        struct GenerateScope {
            std::string scope;                       // "<module>.<label>"
            std::unordered_set<std::string, TransparentStringHash, std::equal_to<>>
                names;                               // declared directly in the block
            // Generate blocks pre-collect their direct member declarations.
            // Subroutine and statement-block scopes instead pick declarators up
            // as the walk reaches them, which is free: SystemVerilog requires a
            // local to be declared before it is used, so the set is already
            // complete by the time a use is visited.
            bool collect_declarators{false};
        };
        std::vector<GenerateScope> generate_scopes;
        struct UnnamedGenerateDeclarator {
            slang::parsing::Token name;
            std::string scope; // the block's, as its uses spell it
            // What the declaration injection gave it: the nearest named
            // ancestor block's identity, or nothing without one.
            std::string injected_id;
        };
        std::vector<UnnamedGenerateDeclarator> unnamed_generate_declarators;
        std::vector<std::string> named_generate_labels;

        /// Innermost enclosing lexical scope that declares @p name, if any.
        const GenerateScope* generate_scope_for(std::string_view name) const {
            for (auto it = generate_scopes.rbegin(); it != generate_scopes.rend(); ++it)
                if (!it->names.empty() && it->names.find(name) != it->names.end())
                    return &*it;
            return nullptr;
        }

        /// Push a lexical scope that collects its declarations as they are met.
        ///
        /// The scope identity has to name an owner.  A bare `run::item` would be
        /// spelled the same in every file that happens to declare a `run` task
        /// with an `item` local, which would merge unrelated locals across the
        /// project.  Without an owner, leave the declarations unresolved (`name:`)
        /// and let the AST verification path in find_references() decide.
        void push_declaring_scope(std::string_view label) {
            const std::string_view owner =
                !current_class_bare.empty()
                    ? std::string_view(current_class_bare)
                    : (!current_class.empty() ? std::string_view(current_class)
                                              : std::string_view(current_module));
            GenerateScope scope;
            if (!owner.empty()) {
                scope.scope = std::string(owner) + "." + std::string(label);
                scope.collect_declarators = true;
            }
            generate_scopes.push_back(std::move(scope));
        }

        struct TypeImport {
            std::string package_name;
            std::string symbol_name;
            bool wildcard{false};
        };
        std::vector<TypeImport> visible_type_imports;
        std::string scope_key; // reused buffer for lookup key construction

        struct DeferredInvocation {
            slang::parsing::Token name_token;
            std::string rendered_name;
            std::string class_ctx;
            std::string class_bare_ctx;
            std::string module_ctx;
            SubroutineOwnerKind module_kind_ctx{SubroutineOwnerKind::Module};
            std::string package_ctx;
        };
        std::vector<DeferredInvocation> deferred_invocations;

        SourceFileIdResolver& file_ids;
        // Per-buffer classification, populated on first token seen from each
        // buffer so the SourceManager is queried only once per buffer.  slang
        // gives every macro argument its own expansion buffer, distinct from the
        // one holding the macro body, so the answer really is uniform per buffer.
        enum class BufferKind : uint8_t { File, MacroBody, MacroArgument };
        std::unordered_map<uint32_t, BufferKind> buffer_kinds;
        // Token locations whose identity is already fully decided by a specific
        // handler, so the generic name fallback in visitToken() must not add a
        // second, wrong identity for them.  Key = (buf_id << 32) | offset.
        std::unordered_set<uint64_t> classified_tokens;

        static uint64_t token_key(const slang::parsing::Token& token) {
            return (static_cast<uint64_t>(token.location().buffer().getId()) << 32) |
                   static_cast<uint64_t>(token.location().offset());
        }

        // Names declared in the subroutine currently being walked, collected as
        // the walk reaches them rather than by a separate pre-pass.
        //
        // SystemVerilog requires a subroutine's variables to be declared before
        // they are used, so by the time a use is visited its declarator already
        // is in the set.  A pre-pass would traverse every subroutine body twice
        // for the same answer.  Ports are covered too: the prototype is part of
        // the same node and is visited ahead of the body.
        void handle(const DeclaratorSyntax& node) {
            if (in_subroutine_ && node.name)
                subroutine_locals.insert(std::string(node.name.valueText()));
            if (node.name && !generate_scopes.empty() &&
                generate_scopes.back().collect_declarators)
                generate_scopes.back().names.insert(std::string(node.name.valueText()));
            visitDefault(node);
        }

        CombinedVisitor(SyntaxIndex& index, const slang::SourceManager& sm,
                        decltype(add_reference)& add_reference,
                        const std::unordered_set<std::string>& module_values,
                        const std::unordered_map<std::string, std::string>& module_value_types,
                        const std::unordered_set<std::string>& package_values,
                        const std::unordered_set<std::string>& class_fields,
                        const std::unordered_map<std::string, std::string>& unique_class_scopes,
                        const std::unordered_map<std::string, std::string>& typedef_fields,
                        const std::unordered_map<std::string, std::string>& unique_typedef_scopes,
                        const std::unordered_map<std::string, std::string>& unique_enum_member_ids,
                        const std::unordered_map<std::string, std::string>& unique_type_ids,
                        const std::unordered_map<std::string, std::string>& package_type_ids,
                        std::unordered_map<std::string, SourceFileID>& declared_subroutines,
                        const decltype(module_owner_kind)& module_owner_kind,
                        const decltype(resolve_subroutine_owner_from_qualified_name)& resolve_subroutine_owner,
                        SourceFileIdResolver& file_ids)
            : index(index), sm(sm), add_ref(add_reference), module_values(module_values),
              module_value_types(module_value_types), package_values(package_values),
              class_fields(class_fields), unique_class_scopes(unique_class_scopes),
              typedef_fields(typedef_fields),
              unique_typedef_scopes(unique_typedef_scopes),
              unique_enum_member_ids(unique_enum_member_ids), unique_type_ids(unique_type_ids),
              package_type_ids(package_type_ids), declared_subroutines(declared_subroutines),
              module_kind_fn(module_owner_kind),
              resolve_subroutine_owner(resolve_subroutine_owner),
              file_ids(file_ids) {}

        void handle(const ModuleDeclarationSyntax& node) {
            const std::string module_name(node.header->name.valueText());
            if (!module_name.empty())
                add_ref(node.header->name, symbol_canonical("module", {}, module_name));

            auto previous_module = current_module;
            auto previous_module_kind = current_module_kind;
            auto previous_package = current_package;
            const auto* previous_module_node = current_module_node;
            current_module_node = &node;
            const auto import_stack_size = visible_type_imports.size();
            if (node.kind == SyntaxKind::PackageDeclaration) {
                current_package = module_name;
                current_module.clear();
                current_module_kind = SubroutineOwnerKind::Module;
            } else {
                current_module = module_name;
                current_module_kind = module_kind_fn(node.kind);
            }
            visitDefault(node);
            current_module = std::move(previous_module);
            current_module_kind = std::move(previous_module_kind);
            current_package = std::move(previous_package);
            current_module_node = previous_module_node;
            visible_type_imports.resize(import_stack_size);
        }

        void handle(const CheckerDeclarationSyntax& node) {
            auto previous_module = current_module;
            auto previous_module_kind = current_module_kind;
            const auto import_stack_size = visible_type_imports.size();
            current_module = std::string(node.name.valueText());
            current_module_kind = SubroutineOwnerKind::Checker;
            visitDefault(node);
            current_module = std::move(previous_module);
            current_module_kind = std::move(previous_module_kind);
            visible_type_imports.resize(import_stack_size);
        }

        void handle(const ClassDeclarationSyntax& node) {
            const std::string class_name(node.name.valueText());
            const std::string parent_scope = !current_package.empty() ? current_package : std::string{};
            if (!class_name.empty())
                add_ref(node.name, symbol_canonical("class", parent_scope, class_name));

            // An `extends` clause names a class, and that is knowable from syntax
            // alone -- this shard need not have parsed the base class's file.
            // Emit the same `class::` identity the base's declaration carries, so
            // renaming a class also rewrites `extends` in the files that derive
            // from it instead of silently leaving them pointing at a name that no
            // longer exists.
            //
            // This is added alongside, not instead of, whatever identity the
            // generic token fallback assigns the same token: an unqualified base
            // may be a package class reached by a wildcard import, and that path
            // is bridged through the `name:` occurrence.
            if (node.extendsClause && node.extendsClause->baseName) {
                if (const auto base_token = last_identifier_token(*node.extendsClause->baseName)) {
                    const auto rendered = render_syntax_node_text(sm, *node.extendsClause->baseName);
                    const auto qualified = rendered.substr(0, rendered.find('#'));
                    const auto base_name = base_class_lookup_name(qualified);
                    std::string base_scope;
                    if (const auto sep = qualified.rfind("::"); sep != std::string::npos)
                        base_scope = trim_copy(qualified.substr(0, sep));
                    if (!base_name.empty()) {
                        // An unqualified base inside a package resolves in that
                        // package first, and that is where the declaration emits
                        // its own `class::<package>::<name>` identity.  Without
                        // this spelling the two never meet, so references started
                        // from the `extends` clause find only the clause itself --
                        // and rename then rewrites `extends` alone, leaving the
                        // class declaration untouched and the code uncompilable.
                        //
                        // Emitted *before* the bare spelling on purpose:
                        // symbol_id_for_index_location() takes the first
                        // acceptable entry at a location, so the package-scoped
                        // identity is the one a search started from this token
                        // adopts.  The bare spelling is still emitted after it,
                        // so a base reached by a wildcard import from another
                        // package keeps matching through the `name:` bridge.
                        if (base_scope.empty() && !current_package.empty())
                            add_ref(base_token,
                                    symbol_canonical("class", current_package, base_name));
                        add_ref(base_token, symbol_canonical("class", base_scope, base_name));
                    }
                }
            }

            auto previous_class = current_class;
            const auto previous_class_bare = current_class_bare;
            const bool previous_has_base = current_class_has_base;
            auto previous_class_base = current_class_base;
            const auto import_stack_size = visible_type_imports.size();
            if (!current_class.empty())
                current_class += "::" + class_name;
            else
                current_class = parent_scope.empty() ? class_name : parent_scope + "::" + class_name;
            current_class_bare = class_name;
            current_class_has_base = node.extendsClause != nullptr;
            current_class_base.clear();
            if (node.extendsClause && node.extendsClause->baseName) {
                const auto rendered = render_syntax_node_text(sm, *node.extendsClause->baseName);
                current_class_base = base_class_lookup_name(rendered.substr(0, rendered.find('#')));
            }
            visitDefault(node);
            current_class = std::move(previous_class);
            current_class_bare = previous_class_bare;
            current_class_has_base = previous_has_base;
            current_class_base = std::move(previous_class_base);
            visible_type_imports.resize(import_stack_size);
        }

        /// Whether the class around the walk, or a base this shard declares, has a
        /// member @p name: it hides a package's class, value or function of that
        /// name from a use in the class.
        bool class_declares_member(std::string_view name) const {
            if (current_class_bare.empty())
                return false;
            const auto [it, added] = members_of_class.try_emplace(current_class);
            auto& members = it->second;
            if (added) {
                std::unordered_set<std::string> visited;
                for (auto cls = current_class_bare; !cls.empty() && visited.insert(cls).second;) {
                    const auto found = index.class_by_name.find(cls);
                    if (found == index.class_by_name.end() || found->second >= index.classes.size())
                        break;
                    const auto& entry = index.classes[found->second];
                    for (const auto& field : entry.fields)
                        members.insert(field.name);
                    for (const auto& method : entry.methods)
                        members.insert(method.name);
                    cls = base_class_lookup_name(entry.base_class);
                }
            }
            return members.contains(std::string(name));
        }

        std::optional<std::string> subroutine_id_for_unqualified_name(std::string_view name) const {
            if (!current_class.empty()) {
                // Methods are keyed on the bare class name (see the declaration
                // handlers), not on `pkg::cls`.
                const std::string_view owner = current_class_bare.empty()
                                                   ? std::string_view(current_class)
                                                   : std::string_view(current_class_bare);
                const auto key = subroutine_scope_key(SubroutineOwnerKind::Class, owner, name);
                if (declared_subroutines.contains(key))
                    return subroutine_symbol_id(SubroutineOwnerKind::Class, owner, name);
                // An inherited one: visitToken() records it as `class_member::`.
                if (class_declares_member(name))
                    return std::nullopt;
            }
            if (!current_module.empty()) {
                const auto key = subroutine_scope_key(current_module_kind, current_module, name);
                if (declared_subroutines.contains(key))
                    return subroutine_symbol_id(current_module_kind, current_module, name);
            }
            if (!current_package.empty()) {
                const auto key = subroutine_scope_key(SubroutineOwnerKind::Package, current_package, name);
                if (declared_subroutines.contains(key))
                    return subroutine_symbol_id(SubroutineOwnerKind::Package, current_package, name);
            }
            const auto key = subroutine_scope_key(SubroutineOwnerKind::Unit, {}, name);
            if (declared_subroutines.contains(key))
                return subroutine_symbol_id(SubroutineOwnerKind::Unit, {}, name);
            return std::nullopt;
        }

        std::optional<std::string> subroutine_id_for_invocation_name(
            std::string_view rendered_name) const {
            const size_t last_scope = rendered_name.rfind("::");
            if (last_scope == std::string_view::npos)
                return subroutine_id_for_unqualified_name(rendered_name);
            const auto callee = final_name_from_qualified_name(rendered_name);
            auto [owner_kind, owner_name] =
                resolve_subroutine_owner(rendered_name, SubroutineOwnerKind::Unit, std::string_view{});
            const auto key = subroutine_scope_key(owner_kind, owner_name, callee);
            if (!declared_subroutines.contains(key))
                return std::nullopt;
            return subroutine_symbol_id(owner_kind, owner_name, callee);
        }

        void handle(const FunctionDeclarationSyntax& node) {
            // `task drv::run(); ... endtask` is outside the class body, but its
            // body is in the class's scope: a bare `one(2)` is drv's method and
            // a bare `n` drv's field.  Walk it with drv as the current class.
            std::optional<std::string> out_of_block_class;
            if (node.prototype && node.prototype->name) {
                const auto qualified_name = render_syntax_node_text(sm, *node.prototype->name);
                const auto name_token = last_identifier_token(*node.prototype->name);
                if (name_token) {
                    const auto name = std::string(name_token.valueText());
                    auto [owner_kind, owner_name] =
                        resolve_subroutine_owner(
                            qualified_name,
                            current_class.empty()
                                ? (current_module.empty()
                                       ? (current_package.empty() ? SubroutineOwnerKind::Unit
                                                                  : SubroutineOwnerKind::Package)
                                       : current_module_kind)
                                : SubroutineOwnerKind::Class,
                            current_class.empty()
                                ? (current_module.empty() ? std::string_view(current_package)
                                                          : std::string_view(current_module))
                                // Call sites, out-of-body definitions and extern
                                // prototypes all key a method on the bare class
                                // name; spelling an inline declaration's owner
                                // `pkg::cls` here would give the same method two
                                // identities and leave references from the
                                // declaration empty.
                                : (current_class_bare.empty()
                                       ? std::string_view(current_class)
                                       : std::string_view(current_class_bare)));
                    declared_subroutines.insert_or_assign(
                        subroutine_scope_key(owner_kind, owner_name, name),
                        file_ids.for_token(index, sm, name_token));
                    add_ref(name_token, subroutine_symbol_id(owner_kind, owner_name, name));
                    if (owner_kind == SubroutineOwnerKind::Class && current_class.empty())
                        out_of_block_class = owner_name;
                }
            }

            auto previous_class = current_class;
            auto previous_class_bare = current_class_bare;
            const bool previous_has_base = current_class_has_base;
            auto previous_class_base = current_class_base;
            const bool previously_out_of_block = in_out_of_block_;
            in_out_of_block_ = out_of_block_class.has_value();
            if (out_of_block_class) {
                current_class_bare = *out_of_block_class;
                // Same scoped spelling the class body is walked with, so
                // class_fields lookups agree.
                current_class = current_package.empty()
                                    ? *out_of_block_class
                                    : current_package + "::" + *out_of_block_class;
                current_class_has_base = false;
                current_class_base.clear();
                for (const auto& cls : index.classes) {
                    if (cls.name != *out_of_block_class)
                        continue;
                    if (!cls.parent_scope.empty())
                        current_class = cls.parent_scope + "::" + cls.name;
                    current_class_has_base = !cls.base_class.empty();
                    current_class_base = base_class_lookup_name(
                        cls.base_class.substr(0, cls.base_class.find('#')));
                    break;
                }
            }

            auto previous_locals = std::move(subroutine_locals);
            auto previous_value_types = std::move(subroutine_value_types);
            const bool previously_in_subroutine = in_subroutine_;
            subroutine_locals.clear();
            subroutine_value_types.clear();
            in_subroutine_ = true;
            push_declaring_scope(subroutine_scope_label(node));
            visitDefault(node);
            generate_scopes.pop_back();
            in_subroutine_ = previously_in_subroutine;
            subroutine_locals = std::move(previous_locals);
            subroutine_value_types = std::move(previous_value_types);
            current_class = std::move(previous_class);
            current_class_bare = std::move(previous_class_bare);
            current_class_has_base = previous_has_base;
            current_class_base = std::move(previous_class_base);
            in_out_of_block_ = previously_out_of_block;
        }

        // Its arguments, and those of its `with function sample(...)`, are no
        // members of the class around it: a field may have the same name.
        void handle(const CovergroupDeclarationSyntax& node) {
            auto previous_locals = subroutine_locals;
            auto previous_value_types = subroutine_value_types;
            const bool previously_in_subroutine = std::exchange(in_subroutine_, true);
            push_declaring_scope(node.name.valueText());
            visitDefault(node);
            generate_scopes.pop_back();
            in_subroutine_ = previously_in_subroutine;
            subroutine_locals = std::move(previous_locals);
            subroutine_value_types = std::move(previous_value_types);
        }

        /// Stable label for a subroutine's lexical scope.
        std::string subroutine_scope_label(const FunctionDeclarationSyntax& node) const {
            if (node.prototype && node.prototype->name) {
                if (const auto token = last_identifier_token(*node.prototype->name))
                    return std::string(token.valueText());
            }
            const auto [line, col] = token_pos(sm, node.getFirstToken());
            return "sub@" + std::to_string(line) + ":" + std::to_string(col);
        }

        // Same reasoning as the generate block below: a declaration written
        // inside begin/end is a different object from a module-level one that
        // shares its name.  A block that declares nothing never matches in
        // generate_scope_for(), so unnamed blocks cost nothing.
        /// Whether this block declares anything of its own.
        ///
        /// A block that declares nothing can never shadow, so it needs no scope
        /// and no identity string.  Checking is a shallow walk over the block's
        /// direct items; building the scope for every begin/end in the design
        /// is not.
        static bool block_declares_anything(const BlockStatementSyntax& node) {
            for (const auto* item : node.items) {
                if (!item)
                    continue;
                if (item->kind == SyntaxKind::DataDeclaration ||
                    item->kind == SyntaxKind::LocalVariableDeclaration ||
                    item->kind == SyntaxKind::NetDeclaration)
                    return true;
            }
            return false;
        }

        void handle(const BlockStatementSyntax& node) {
            if (!block_declares_anything(node)) {
                visitDefault(node);
                return;
            }
            std::string label;
            if (node.blockName)
                label = std::string(node.blockName->name.valueText());
            if (label.empty() && node.label)
                label = std::string(node.label->name.valueText());
            if (label.empty()) {
                const auto [line, col] = token_pos(sm, node.begin);
                label = "blk@" + std::to_string(line) + ":" + std::to_string(col);
            }
            push_declaring_scope(label);
            visitDefault(node);
            generate_scopes.pop_back();
        }

        // `extern function void bump(int amount);` declares the method just as
        // much as the out-of-body `function void base_c::bump(...)` that follows
        // it, and in UVM code the prototype is the only declaration visible in
        // the class body.  Classifying it as an unresolved `name:` occurrence
        // left references and rename empty when started from there.
        void handle(const ClassMethodPrototypeSyntax& node) {
            const auto& proto = *node.prototype;
            if (proto.name) {
                const auto name_token = last_identifier_token(*proto.name);
                if (name_token && !current_class.empty()) {
                    const auto name = std::string(name_token.valueText());
                    const std::string_view owner =
                        current_class_bare.empty() ? std::string_view(current_class)
                                                   : std::string_view(current_class_bare);
                    declared_subroutines.insert_or_assign(
                        subroutine_scope_key(SubroutineOwnerKind::Class, owner, name),
                        file_ids.for_token(index, sm, name_token));
                    add_ref(name_token,
                            subroutine_symbol_id(SubroutineOwnerKind::Class, owner, name));
                }
            }
            // The prototype's formals name nothing outside it: not a same-named
            // field, and no `name:` occurrence for the include bridge to hand
            // to one.  Their types are not class property types either.
            if (proto.portList) {
                for (const auto* port : proto.portList->ports)
                    if (const auto* p = port ? port->as_if<FunctionPortSyntax>() : nullptr)
                        classified_tokens.insert(token_key(p->declarator->name));
            }
            auto previous_locals = std::move(subroutine_locals);
            auto previous_value_types = std::move(subroutine_value_types);
            const bool previously_in_subroutine = in_subroutine_;
            subroutine_locals.clear();
            subroutine_value_types.clear();
            in_subroutine_ = true;
            visitDefault(node);
            in_subroutine_ = previously_in_subroutine;
            subroutine_locals = std::move(previous_locals);
            subroutine_value_types = std::move(previous_value_types);
        }

        void add_subroutine_invocation_ref(const slang::parsing::Token& name_token,
                                           std::string_view rendered_name,
                                           std::string_view module_ctx,
                                           SubroutineOwnerKind module_kind_ctx,
                                           const std::string& resolved_id) {
            add_ref(name_token, resolved_id);

            // If the subroutine resolved to a non-unit scope (module/interface/
            // program/etc.) but its declaration came from a different source
            // file than the call site, also emit a unit_subroutine SymbolID for
            // the call.  This is the important include-file bridge:
            //
            //   // params.svh, opened standalone by the user
            //   task add_number(); endtask        -> unit_subroutine::add_number
            //
            //   // memory_top.sv project shard
            //   `include "params.svh"             -> declaration token may be
            //                                        indexed as memory_top-local
            //   initial add_number();             -> module_subroutine::memory_top::add_number
            //
            // A find-references request started from params.svh uses the unit
            // SymbolID.  Without this extra occurrence on the call token, the
            // compact closed-file shard cannot match the call without an AST
            // re-walk.  Apply this to both immediate and deferred invocations;
            // the original c63ba94 fix only covered the deferred path, so calls
            // after their included declaration still missed this bridge ID.
            if (module_ctx.empty())
                return;

            const auto callee = final_name_from_qualified_name(rendered_name);
            const auto mkey = subroutine_scope_key(module_kind_ctx, module_ctx, callee);
            auto dit = declared_subroutines.find(mkey);
            if (dit == declared_subroutines.end())
                return;

            const auto call_fid = file_ids.for_token(index, sm, name_token);
            if (dit->second == call_fid || dit->second == kInvalidSourceFileID ||
                call_fid == kInvalidSourceFileID)
                return;

            const auto unit_id = subroutine_symbol_id(SubroutineOwnerKind::Unit, {}, callee);
            if (unit_id != resolved_id)
                add_ref(name_token, unit_id);
        }

        void handle(const InvocationExpressionSyntax& node) {
            if (node.left) {
                slang::parsing::Token name_token;
                std::string rendered_name;
                // Fast path: simple function call foo(...) — avoid token iteration.
                if (const auto* iname = node.left->as_if<IdentifierNameSyntax>()) {
                    name_token = iname->identifier;
                    if (name_token)
                        rendered_name = std::string(name_token.valueText());
                } else {
                    name_token = last_identifier_token(*node.left);
                    if (name_token)
                        rendered_name = render_syntax_node_text(sm, *node.left);
                }
                if (name_token && !rendered_name.empty()) {
                    if (auto id = subroutine_id_for_invocation_name(rendered_name)) {
                        add_subroutine_invocation_ref(name_token, rendered_name, current_module,
                                                      current_module_kind, *id);
                    } else {
                        deferred_invocations.push_back({name_token, std::move(rendered_name),
                                                        current_class, current_class_bare,
                                                        current_module,
                                                        current_module_kind, current_package});
                    }
                }
            }
            visitDefault(node);
        }

        void resolve_deferred_invocations() {
            for (auto& inv : deferred_invocations) {
                current_class = inv.class_ctx;
                current_class_bare = inv.class_bare_ctx;
                current_module = inv.module_ctx;
                current_module_kind = inv.module_kind_ctx;
                current_package = inv.package_ctx;
                if (auto id = subroutine_id_for_invocation_name(inv.rendered_name))
                    add_subroutine_invocation_ref(inv.name_token, inv.rendered_name,
                                                  inv.module_ctx, inv.module_kind_ctx, *id);
            }
            deferred_invocations.clear();
        }

        void handle(const PackageImportDeclarationSyntax& node) {
            for (const auto* item : node.items) {
                if (!item)
                    continue;
                TypeImport import;
                import.package_name = std::string(item->package.valueText());
                import.wildcard = item->item.kind == slang::parsing::TokenKind::Star;
                if (!import.wildcard)
                    import.symbol_name = std::string(item->item.valueText());
                if (!import.package_name.empty())
                    visible_type_imports.push_back(std::move(import));
            }
            visitDefault(node);
        }

        std::optional<std::string> imported_type_id_for_unqualified_name(
            std::string_view name) const {
            for (auto it = visible_type_imports.rbegin(); it != visible_type_imports.rend(); ++it) {
                if (!it->wildcard && it->symbol_name != name)
                    continue;
                const auto type_it =
                    package_type_ids.find(it->package_name + "\n" + std::string(name));
                if (type_it != package_type_ids.end())
                    return type_it->second;
            }
            return std::nullopt;
        }

        void handle(const GenerateBlockSyntax& node) {
            GenerateScope scope;
            const auto* name_clause = node.beginName ? node.beginName : node.endName;
            std::string label = name_clause ? std::string(name_clause->name.valueText())
                                            : std::string{};
            if (label.empty() && node.label)
                label = std::string(node.label->name.valueText());
            const bool unnamed = label.empty();
            if (unnamed) {
                // An unnamed block still shadows; key it on where it starts so the
                // identity is stable for a given source text.
                const auto [line, col] = token_pos(sm, node.begin);
                label = "genblk@" + std::to_string(line) + ":" + std::to_string(col);
            }
            scope.scope = current_module.empty() ? label : current_module + "." + label;

            for (const auto* member : node.members) {
                const auto* data = member ? member->as_if<DataDeclarationSyntax>() : nullptr;
                const auto* net = member ? member->as_if<NetDeclarationSyntax>() : nullptr;
                const auto collect = [&](const auto& declarators) {
                    for (const auto* decl : declarators) {
                        if (!decl)
                            continue;
                        scope.names.insert(std::string(decl->name.valueText()));
                        if (unnamed) {
                            const auto name = decl->name.valueText();
                            unnamed_generate_declarators.push_back(
                                {decl->name, scope.scope,
                                 named_generate_labels.empty()
                                     ? std::string{}
                                     : symbol_canonical("module_signal",
                                                        current_module + "." +
                                                            named_generate_labels.back(),
                                                        name)});
                        }
                    }
                };
                if (data)
                    collect(data->declarators);
                else if (net)
                    collect(net->declarators);
            }

            // Keep the block's members reachable after the walk leaves it: a
            // use written outside, `g_lane[0].acc`, names them through the
            // label and must not be merged with a same-named module signal.
            for (const auto& member_name : scope.names)
                generate_block_members.insert(scope.scope + "\n" + member_name);

            generate_scopes.push_back(std::move(scope));
            if (!unnamed)
                named_generate_labels.push_back(label);
            visitDefault(node);
            if (!unnamed)
                named_generate_labels.pop_back();
            generate_scopes.pop_back();
        }

        void handle(const TypedefDeclarationSyntax& node) {
            const std::string typedef_name(node.name.valueText());
            const std::string parent_scope = !current_package.empty() ? current_package : std::string{};
            if (!typedef_name.empty())
                add_ref(node.name, symbol_canonical("typedef", parent_scope, typedef_name));
            // Struct/union field declarators are already recorded as
            // `typedef_field::<scope>::<field>` by the declaration injection
            // pass.  Without marking them here the generic fallback below would
            // additionally tag them `module_signal::<enclosing>::<field>` when
            // the enclosing module happens to declare a same-named signal, so
            // renaming that signal would also rewrite the struct field.
            if (const auto* struct_type = node.type->as_if<StructUnionTypeSyntax>()) {
                for (const auto* member : struct_type->members) {
                    if (!member)
                        continue;
                    for (const auto* decl : member->declarators) {
                        if (decl)
                            classified_tokens.insert(token_key(decl->name));
                    }
                }
            }
            visitDefault(node);
        }

        void handle(const ScopedNameSyntax& node) {
            if (!node.left || !node.right) { visitDefault(node); return; }

            // Fast path: scope::name where both sides are simple identifiers.
            // Avoids token iteration and string construction in render_syntax_node_text.
            // Only `::` is a package qualification.  slang also models dotted
            // member/hierarchical names as ScopedNameSyntax.
            const bool package_scope =
                node.separator.kind == slang::parsing::TokenKind::DoubleColon;

            if (const auto* lname = node.left->as_if<IdentifierNameSyntax>()) {
                if (const auto* rname = node.right->as_if<IdentifierNameSyntax>()) {
                    const std::string_view scope_sv = lname->identifier.valueText();
                    const std::string_view name_sv = rname->identifier.valueText();
                    if (!scope_sv.empty() && !name_sv.empty()) {
                        scope_key = scope_sv;
                        scope_key += '\n';
                        scope_key.append(name_sv);
                        if (const auto it = package_type_ids.find(scope_key);
                            it != package_type_ids.end()) {
                            add_ref(rname->identifier, it->second);
                            node.left->visit(*this);
                            return;
                        }
                        // A qualified package value (`p1::WIDTH`) must carry the
                        // same SymbolID as its declaration so find-references
                        // groups the two.  Without this it falls through to the
                        // unresolved `name:<ident>` fallback.
                        if (package_scope && package_values.contains(scope_key)) {
                            add_ref(rname->identifier,
                                    symbol_canonical("package_value", scope_sv, name_sv));
                            node.left->visit(*this);
                            return;
                        }
                        // `p1::WIDTH` where this shard never parsed p1.  The
                        // tables above only know packages declared here, so a
                        // cross-file qualified reference would otherwise decay
                        // to `name:<ident>` and be reachable only through the
                        // import bridge -- which a file that qualifies instead
                        // of importing can never satisfy.  The qualifier is
                        // right there in the source, so record scope and name
                        // and let find_references decide what kind it was.
                        if (package_scope) {
                            add_ref(rname->identifier,
                                    symbol_canonical("scoped_member", scope_sv, name_sv));
                            node.left->visit(*this);
                            return;
                        }
                    }
                    visitDefault(node);
                    return;
                }
            }

            // Slow path: complex names (e.g., pkg::sub::Type).
            const auto scope = render_syntax_node_text(sm, *node.left);
            const auto name_token = last_identifier_token(*node.right);
            if (!scope.empty() && name_token) {
                const std::string name(name_token.valueText());
                const auto key = scope + "\n" + name;
                if (const auto it = package_type_ids.find(key); it != package_type_ids.end()) {
                    add_ref(name_token, it->second);
                    node.left->visit(*this);
                    return;
                }
                if (package_scope && package_values.contains(key)) {
                    add_ref(name_token, symbol_canonical("package_value", scope, name));
                    node.left->visit(*this);
                    return;
                }
                // Same cross-shard recovery as the fast path above.
                if (package_scope) {
                    add_ref(name_token, symbol_canonical("scoped_member", scope, name));
                    node.left->visit(*this);
                    return;
                }
            }
            visitDefault(node);
        }

        void handle(const HierarchyInstantiationSyntax& node) {
            const std::string module_name(node.type.valueText());
            if (!module_name.empty())
                add_ref(node.type, symbol_canonical("module", {}, module_name));

            if (node.parameters) {
                for (const auto* parameter : node.parameters->parameters) {
                    const auto* named =
                        parameter ? parameter->as_if<NamedParamAssignmentSyntax>() : nullptr;
                    if (!named)
                        continue;
                    const std::string param_name(named->name.valueText());
                    if (!module_name.empty() && !param_name.empty()) {
                        add_ref(named->name,
                                symbol_canonical("module_param", module_name, param_name));
                        classified_tokens.insert(token_key(named->name));
                    }
                }
            }

            for (const auto* instance : node.instances) {
                if (!instance)
                    continue;
                if (instance->decl) {
                    const std::string instance_name(instance->decl->name.valueText());
                    if (!current_module.empty() && !instance_name.empty())
                        add_ref(instance->decl->name,
                                symbol_canonical("instance", current_module, instance_name));
                }
                for (const auto* connection : instance->connections) {
                    const auto* named =
                        connection ? connection->as_if<NamedPortConnectionSyntax>() : nullptr;
                    if (!named)
                        continue;
                    const std::string port_name(named->name.valueText());
                    if (!module_name.empty() && !port_name.empty()) {
                        // `.p,` -- no parenthesised expression -- is shorthand
                        // for `.p(p)`, so the token means the instantiated
                        // module's port *and* the enclosing module's signal.
                        // `.p()` has no expression either, but leaves p unconnected.
                        const bool implicit = !named->openParen;
                        add_ref(named->name,
                                symbol_canonical("module_port", module_name, port_name),
                                implicit ? RefForm::ImplicitPortName : RefForm::Plain);
                        // `.p(expr)` names a port of the instantiated module.  It is
                        // not a reference to a same-named signal of the enclosing
                        // module, so keep the generic fallback from also tagging it
                        // `module_signal::<enclosing>::p`.  The shorthand *is* such
                        // a reference, so it must go on to the fallback: suppressing
                        // it there is what dropped those sites from references, and
                        // so from rename.
                        if (!implicit)
                            classified_tokens.insert(token_key(named->name));
                    }
                }
            }

            visitDefault(node);
        }

        /// The class or typedef a declaration's type names, bare: `bus_item`,
        /// `pkg::bus_item`, `uvm_analysis_port #(bus_item)` -> the last scope
        /// segment without parameters.  Empty for any other type.
        static std::string named_type_name(const slang::syntax::DataTypeSyntax* type) {
            const auto* named = type ? type->as_if<NamedTypeSyntax>() : nullptr;
            if (!named)
                return {};
            const NameSyntax* name = named->name;
            while (const auto* scoped = name->as_if<ScopedNameSyntax>())
                name = scoped->right;
            if (const auto* id = name->as_if<IdentifierNameSyntax>())
                return std::string(id->identifier.valueText());
            if (const auto* cls = name->as_if<ClassNameSyntax>())
                return std::string(cls->identifier.valueText());
            return {};
        }

        void remember_class_scope_value_type(const slang::syntax::DataTypeSyntax* type,
                                             const DeclaratorSyntax& decl) {
            if (current_class_bare.empty() || decl.name.valueText().empty())
                return;
            auto type_name = named_type_name(type);
            if (type_name.empty())
                return;
            std::string name(decl.name.valueText());
            if (in_subroutine_)
                subroutine_value_types[std::move(name)] = std::move(type_name);
            else
                class_property_types[current_class_bare + "\n" + name] = std::move(type_name);
        }

        void handle(const NamedTypeSyntax& node) {
            const auto previous = type_name_token_;
            type_name_token_.reset();
            if (const auto* id = node.name->as_if<IdentifierNameSyntax>())
                type_name_token_ = token_key(id->identifier);
            else if (const auto* cls = node.name->as_if<ClassNameSyntax>())
                type_name_token_ = token_key(cls->identifier);
            visitDefault(node);
            type_name_token_ = previous;
        }

        // A DPI import's formals name nothing outside the prototype; left as
        // `name:` they reached a same-named field through the include bridge.
        void handle(const DPIImportSyntax& node) {
            if (node.method->portList) {
                for (const auto* port : node.method->portList->ports)
                    if (const auto* p = port ? port->as_if<FunctionPortSyntax>() : nullptr)
                        classified_tokens.insert(token_key(p->declarator->name));
            }
            visitDefault(node);
        }

        void handle(const FunctionPortSyntax& node) {
            remember_class_scope_value_type(node.dataType, *node.declarator);
            visitDefault(node);
        }

        void remember_current_module_value_type(const slang::syntax::DataTypeSyntax* type,
                                                const slang::syntax::SeparatedSyntaxList<slang::syntax::DeclaratorSyntax>& declarators) {
            if (type && !current_class_bare.empty()) {
                for (const auto* decl : declarators)
                    if (decl)
                        remember_class_scope_value_type(type, *decl);
            }
            if (!type || current_module.empty() || !current_class.empty())
                return;
            const std::string canonical_type =
                canonical_type_name_for_references(render_syntax_node_text(sm, *type));
            if (canonical_type.empty())
                return;
            for (const auto* decl : declarators) {
                if (!decl || decl->name.valueText().empty())
                    continue;
                scope_key = current_module;
                scope_key += '\n';
                scope_key += std::string(decl->name.valueText());
                walked_value_types[scope_key] = canonical_type;
            }
        }

        void handle(const LocalVariableDeclarationSyntax& node) {
            remember_current_module_value_type(node.type, node.declarators);
            visitDefault(node);
        }

        void handle(const DataDeclarationSyntax& node) {
            remember_current_module_value_type(node.type, node.declarators);
            visitDefault(node);
        }

        std::optional<std::string> current_module_object_type(std::string_view object_name) {
            if (object_name.empty())
                return std::nullopt;
            if (!current_class_bare.empty()) {
                if (const auto it = subroutine_value_types.find(std::string(object_name));
                    it != subroutine_value_types.end())
                    return it->second;
                scope_key = current_class_bare;
                scope_key += '\n';
                scope_key.append(object_name);
                if (const auto it = class_property_types.find(scope_key);
                    it != class_property_types.end())
                    return it->second;
            }
            if (current_module.empty())
                return std::nullopt;
            scope_key = current_module;
            scope_key += '\n';
            scope_key.append(object_name);
            if (const auto it = walked_value_types.find(scope_key); it != walked_value_types.end())
                return it->second;
            if (const auto it = module_value_types.find(scope_key); it != module_value_types.end())
                return it->second;
            return std::nullopt;
        }

        // Scope under which `field_name` is declared on the class named
        // `object_type`, or nullopt when that class declares no such field.
        // The receiver type is spelled bare at the use site, so a
        // package-scoped class has to be mapped back to its scoped name first.
        std::optional<std::string> class_field_scope(std::string_view object_type,
                                                     std::string_view field_name) {
            if (object_type.empty() || field_name.empty())
                return std::nullopt;
            scope_key = object_type;
            scope_key += '\n';
            scope_key.append(field_name);
            if (class_fields.contains(scope_key))
                return std::string(object_type);
            const auto it = unique_class_scopes.find(std::string(object_type));
            if (it == unique_class_scopes.end() || it->second == object_type)
                return std::nullopt;
            scope_key = it->second;
            scope_key += '\n';
            scope_key.append(field_name);
            if (class_fields.contains(scope_key))
                return it->second;
            return std::nullopt;
        }

        /// A bare type name mapped to the scope its typedef was declared in.
        std::string typedef_scope_for_type(const std::string& type) const {
            if (const auto it = unique_typedef_scopes.find(type);
                it != unique_typedef_scopes.end())
                return it->second;
            return type;
        }

        void handle(const MemberAccessExpressionSyntax& node) {
            const std::string field_name(node.name.valueText());
            const std::string object_name = simple_identifier_from_expr(node.left);
            if (!field_name.empty() && !object_name.empty()) {
                if (auto object_type = current_module_object_type(object_name)) {
                    const auto method_key =
                        subroutine_scope_key(SubroutineOwnerKind::Class, *object_type, field_name);
                    if (declared_subroutines.contains(method_key)) {
                        add_ref(node.name, subroutine_symbol_id(SubroutineOwnerKind::Class,
                                                                *object_type, field_name));
                        if (node.left)
                            node.left->visit(*this);
                        return;
                    }
                }
            }
            if (!current_module.empty() && !field_name.empty() && !object_name.empty()) {
                scope_key = current_module;
                scope_key += '\n';
                scope_key += object_name;
                const auto value_it = walked_value_types.find(scope_key);
                const auto indexed_value_it = module_value_types.find(scope_key);
                if (value_it != walked_value_types.end() || indexed_value_it != module_value_types.end()) {
                    std::string typedef_scope = value_it != walked_value_types.end()
                                                    ? value_it->second
                                                    : indexed_value_it->second;
                    if (const auto scope_it = unique_typedef_scopes.find(typedef_scope);
                        scope_it != unique_typedef_scopes.end())
                        typedef_scope = scope_it->second;
                    scope_key = typedef_scope;
                    scope_key += '\n';
                    scope_key += field_name;
                    if (typedef_fields.contains(scope_key)) {
                        add_ref(node.name,
                                symbol_canonical("typedef_field", typedef_scope, field_name));
                        if (node.left)
                            node.left->visit(*this);
                        return;
                    }
                }
            }
            if (try_add_generate_block_member_reference(
                    node.name, field_name, object_name,
                    current_module_object_type(object_name).has_value()) ||
                try_add_interface_member_reference(node.name, field_name, object_name)) {
                if (node.left)
                    node.left->visit(*this);
                return;
            }
            visitDefault(node);
        }

        // `obj.member` whose receiver type is known here, but whose declaring
        // class lives in a file this shard never parsed.  Record it under the
        // bare type name instead of letting it decay to `name:<member>`, which
        // is too broad to ever be matched back to one class.  find_references()
        // re-scopes this to the declaring package before accepting it.
        //
        // The kind stays deliberately neutral: without the class body this
        // shard cannot tell a field from a method, and claiming either one
        // would make the occurrence unmatchable for the other.
        bool try_add_foreign_member_reference(const slang::parsing::Token& token,
                                              std::string_view member_name,
                                              std::string_view object_name,
                                              const std::optional<std::string>& object_type) {
            if (member_name.empty() || object_name.empty() || !object_type ||
                object_type->empty())
                return false;
            // A type this shard does know was already given its precise
            // SymbolID by one of the attempts above; re-recording it here
            // would attach a second, weaker identity to the same token.
            if (unique_typedef_scopes.contains(*object_type))
                return false;
            // A class this shard declares, whose own body has no such member:
            // the member is inherited (`c2 h; h.m()` with m on c1).  Name the
            // receiver's class so find_references() can complete the hop, and
            // keep the `name:` occurrence the include bridge matches.
            if (unique_class_scopes.contains(*object_type)) {
                add_ref(token,
                        symbol_canonical("class_member", *object_type, std::string(member_name)));
                add_ref(token, "name:" + std::string(member_name));
                return true;
            }
            add_ref(token,
                    symbol_canonical("class_member", *object_type, std::string(member_name)));
            return true;
        }

        /// Where @p token is typed: the text around a macro's argument is there,
        /// not in the expansion.
        slang::SourceLocation written_location(const slang::parsing::Token& token) const {
            auto location = token.location();
            while (sm.isMacroArgLoc(location))
                location = sm.getOriginalLoc(location);
            return location;
        }

        /// Whether a `.` is written right before @p token.
        bool follows_dot(const slang::parsing::Token& token) const {
            const auto written = written_location(token);
            const auto source = sm.getSourceText(written.buffer());
            const size_t i = skip_blanks_and_comments_back(source, written.offset());
            return i > 0 && source[i - 1] == '.';
        }

        std::string object_before_member_dot(const slang::parsing::Token& token) const {
            if (!token || !token.location().valid())
                return {};
            const auto written = written_location(token);
            const auto source = sm.getSourceText(written.buffer());
            size_t i = written.offset();
            if (i > source.size())
                return {};
            i = skip_blanks_and_comments_back(source, i);
            if (i == 0 || source[i - 1] != '.')
                return {};
            --i;
            i = skip_blanks_and_comments_back(source, i);
            // `g_lane[0].acc`, `bus_arr[i].req` — the receiver carries a select.
            // Every copy of a generate loop shares one declaration and every
            // element of an interface array one interface, so the index inside
            // the brackets names no separate object: skip it and read the name.
            if (!skip_select_backward(source, i))
                return {};
            const size_t end = i;
            while (i > 0 && syntax_fragment_edge_is_wordlike(source[i - 1]))
                --i;
            if (i == end)
                return {};
            return std::string(source.substr(i, end - i));
        }

        /// Every receiver segment to the left of a member dot, outermost first.
        ///
        /// `o.a.f` on `f` -> {"o", "a"};  `arr[1].b.g` on `g` -> {"arr", "b"}.
        /// Empty when the token is not preceded by a dot at all.
        ///
        /// object_before_member_dot() reads one segment, which is all a one-dot
        /// access needs.  A longer chain has to be walked whole: the type of
        /// `o.a` is a step, not a name, so nothing shorter can name the field.
        std::vector<std::string> receiver_chain_before_member_dot(
            const slang::parsing::Token& token) const {
            std::vector<std::string> chain;
            if (!token || !token.location().valid())
                return chain;
            const auto written = written_location(token);
            const auto source = sm.getSourceText(written.buffer());
            size_t i = written.offset();
            if (i > source.size())
                return chain;
            // Bounded so a pathological chain cannot walk far.
            while (chain.size() < 8) {
                i = skip_blanks_and_comments_back(source, i);
                if (i == 0 || source[i - 1] != '.')
                    break;
                --i;
                i = skip_blanks_and_comments_back(source, i);
                // A select names no separate object: every element of an array
                // shares one declaration.  Same rule as object_before_member_dot().
                if (!skip_select_backward(source, i))
                    return {};
                const size_t end = i;
                while (i > 0 && syntax_fragment_edge_is_wordlike(source[i - 1]))
                    --i;
                if (i == end)
                    break;
                chain.emplace_back(source.substr(i, end - i));
            }
            std::reverse(chain.begin(), chain.end());
            return chain;
        }

        /// `o.a.f`, `deep.c.b.g`, `arr[1].b.g` — a struct/union field reached
        /// through a receiver that is itself a member access.
        ///
        /// try_add_typedef_field_reference() resolves only `<value>.<field>`,
        /// because the single segment it reads is looked up as a declaration of
        /// the enclosing module.  In a longer chain that segment is a *field*,
        /// which no module declares, so the lookup missed and the occurrence was
        /// dropped -- while go-to-definition resolved the very same token.
        /// References and rename therefore disagreed with definition, and rename
        /// left the deeper use pointing at a field that no longer existed.
        ///
        /// Walks the chain one hop at a time: the head is a declaration this
        /// scope knows, and each field after it carries its own type in
        /// typedef_fields.  Runs only after the one-hop lookup has already
        /// missed, so a one-dot access -- the overwhelmingly common case -- pays
        /// nothing for this.
        bool try_add_nested_typedef_field_reference(const slang::parsing::Token& token,
                                                    std::string_view member_name) {
            if (member_name.empty() || current_module.empty() || typedef_fields.empty())
                return false;
            const auto chain = receiver_chain_before_member_dot(token);
            if (chain.size() < 2)
                return false; // one-hop shape; already handled above
            const auto head_type = current_module_object_type(chain.front());
            if (!head_type || head_type->empty())
                return false;
            std::string scope = typedef_scope_for_type(*head_type);
            for (size_t k = 1; k < chain.size(); ++k) {
                const auto it = typedef_fields.find(scope + "\n" + chain[k]);
                if (it == typedef_fields.end() || it->second.empty())
                    return false;
                scope = typedef_scope_for_type(it->second);
            }
            if (!typedef_fields.contains(scope + "\n" + std::string(member_name)))
                return false;
            // The same SymbolID a one-dot access records, so the declaration
            // matches it with no change to find_references().
            add_ref(token, symbol_canonical("typedef_field", scope, std::string(member_name)));
            return true;
        }

        /// The segment one further left: for `dut.g_lane[0].acc` with the cursor
        /// on `acc`, object_before_member_dot() gives `g_lane` and this gives
        /// `dut`.  Empty when the receiver has no owner of its own.
        std::string owner_before_receiver_dot(const slang::parsing::Token& token,
                                              std::string_view receiver) const {
            if (!token || !token.location().valid() || receiver.empty())
                return {};
            const auto written = written_location(token);
            const auto source = sm.getSourceText(written.buffer());
            size_t i = written.offset();
            if (i > source.size())
                return {};
            // Step back over "<receiver>[...] ." to land just before the
            // receiver, then read one more identifier.
            while (i > 0 && std::isspace(static_cast<unsigned char>(source[i - 1])))
                --i;
            if (i == 0 || source[i - 1] != '.')
                return {};
            --i;
            while (i > 0 && std::isspace(static_cast<unsigned char>(source[i - 1])))
                --i;
            if (!skip_select_backward(source, i))
                return {};
            if (i < receiver.size() ||
                source.substr(i - receiver.size(), receiver.size()) != receiver)
                return {};
            i -= receiver.size();
            while (i > 0 && std::isspace(static_cast<unsigned char>(source[i - 1])))
                --i;
            if (i == 0 || source[i - 1] != '.')
                return {};
            --i;
            while (i > 0 && std::isspace(static_cast<unsigned char>(source[i - 1])))
                --i;
            const size_t end = i;
            while (i > 0 && syntax_fragment_edge_is_wordlike(source[i - 1]))
                --i;
            if (i == end)
                return {};
            return std::string(source.substr(i, end - i));
        }

        bool try_add_class_method_reference(const slang::parsing::Token& token,
                                            std::string_view method_name,
                                            std::string_view object_name,
                                            const std::optional<std::string>& object_type) {
            // Some call forms are not represented as MemberAccessExpressionSyntax
            // by slang's parsed syntax tree, so classify simple object-method
            // tokens from the token fallback as well.  This mirrors the typedef
            // field fallback below and keeps closed includer shards precise:
            //
            //     Packet p;
            //     p.req_data();  // class_method::Packet::req_data
            if (method_name.empty() || object_name.empty() || !object_type)
                return false;
            const auto method_key =
                subroutine_scope_key(SubroutineOwnerKind::Class, *object_type, method_name);
            if (!declared_subroutines.contains(method_key))
                return false;
            add_ref(token, subroutine_symbol_id(SubroutineOwnerKind::Class, *object_type,
                                                std::string(method_name)));
            return true;
        }

        bool try_add_class_field_reference(const slang::parsing::Token& token,
                                           std::string_view field_name,
                                           std::string_view object_name,
                                           const std::optional<std::string>& object_type) {
            // `p.data` is the same declaration as the bare `data` written
            // inside the class body.  Without this the occurrence decays to
            // `name:<field>` and rename skips every use outside that class.
            if (field_name.empty() || object_name.empty() || !object_type)
                return false;
            auto scope = class_field_scope(*object_type, field_name);
            if (!scope)
                return false;
            add_ref(token, symbol_canonical("class_field", *scope, std::string(field_name)));
            return true;
        }

        /// `g_lane[0].acc` written outside the block: the receiver is a
        /// generate-block label, and the member is declared inside it.  Those
        /// declarations already carry the `module_signal::<module>.<label>::`
        /// identity, so the use gets the same one and stops being merged with a
        /// same-named signal of the enclosing module.
        bool try_add_generate_block_member_reference(const slang::parsing::Token& token,
                                                     std::string_view member_name,
                                                     std::string_view object_name,
                                                     bool receiver_has_declared_type) {
            if (member_name.empty() || object_name.empty() || current_module.empty())
                return false;
            // A generate-block label is not a value, so a receiver with a
            // declared type cannot be one.  Checked first: this is what keeps a
            // class-handle-heavy file from paying for the block scan at all.
            if (receiver_has_declared_type)
                return false;
            // A block of *this* module, the common case.  The scan of the
            // enclosing module runs at most once, and only for a file that
            // addresses a block this way.
            const bool block_scan_worthwhile =
                !generate_block_members.empty() ||
                !prescanned_generate_modules.contains(current_module);
            if (block_scan_worthwhile) {
                scope_key = current_module;
                scope_key += '.';
                scope_key.append(object_name);
                const auto scope = scope_key;
                scope_key += '\n';
                scope_key.append(member_name);
                bool found = generate_block_members.contains(scope_key);
                if (!found && prescan_generate_blocks_of_current_module())
                    found = generate_block_members.contains(scope_key);
                if (found) {
                    add_ref(token, symbol_canonical("module_signal", scope, member_name));
                    return true;
                }
            }

            // `dut.g_lane[0].acc` — the block belongs to a module this file only
            // instantiates, so its declarations are in another shard.  The
            // instance names that module, which is the whole identity: the
            // declaring shard spells its block declarations the same way.
            const auto owner = owner_before_receiver_dot(token, object_name);
            if (owner.empty())
                return false;
            for (const auto& inst : index.instances) {
                if (inst.instance_name != owner || inst.module_name.empty())
                    continue;
                if (!inst.parent_module.empty() && inst.parent_module != current_module)
                    continue;
                add_ref(token,
                        symbol_canonical("module_signal",
                                         inst.module_name + "." + std::string(object_name),
                                         member_name));
                return true;
            }
            return false;
        }

        /// Collect every named generate block of the module being walked, so a
        /// forward reference to one resolves.  Runs at most once per module and
        /// only when an indexed/labelled member access asked for it.
        bool prescan_generate_blocks_of_current_module() {
            if (!current_module_node || current_module.empty())
                return false;
            if (!prescanned_generate_modules.insert(current_module).second)
                return false;

            struct Collector : public SyntaxVisitor<Collector> {
                const slang::SourceManager& sm;
                const std::string& module_name;
                std::unordered_set<std::string>& out;

                Collector(const slang::SourceManager& sm, const std::string& module_name,
                          std::unordered_set<std::string>& out)
                    : sm(sm), module_name(module_name), out(out) {}

                void handle(const GenerateBlockSyntax& node) {
                    const auto* name_clause = node.beginName ? node.beginName : node.endName;
                    std::string label = name_clause ? std::string(name_clause->name.valueText())
                                                    : std::string{};
                    if (label.empty() && node.label)
                        label = std::string(node.label->name.valueText());
                    if (!label.empty()) {
                        const std::string scope = module_name + "." + label;
                        for (const auto* member : node.members) {
                            const auto* data =
                                member ? member->as_if<DataDeclarationSyntax>() : nullptr;
                            const auto* net =
                                member ? member->as_if<NetDeclarationSyntax>() : nullptr;
                            if (data) {
                                for (const auto* decl : data->declarators)
                                    if (decl)
                                        out.insert(scope + "\n" +
                                                   std::string(decl->name.valueText()));
                            } else if (net) {
                                for (const auto* decl : net->declarators)
                                    if (decl)
                                        out.insert(scope + "\n" +
                                                   std::string(decl->name.valueText()));
                            }
                        }
                    }
                    visitDefault(node);
                }
            };

            Collector collector(sm, current_module, generate_block_members);
            current_module_node->visit(collector);
            return true;
        }

        /// Interface a receiver refers to: `bus_if.slave bus` names one in its
        /// port type, and `bus_if u_bus (...)` names one as the instantiated
        /// module.  Both facts are already in this shard; the map is built on
        /// first use so files without interface member access never pay for it.
        const std::string* interface_type_for_receiver(std::string_view module_name,
                                                       std::string_view receiver) {
            if (module_name.empty() || receiver.empty())
                return nullptr;
            if (!interface_receivers_ready) {
                interface_receivers_ready = true;
                for (const auto& module : index.modules) {
                    for (const auto& port : module.ports) {
                        // An interface port is written `iface.modport name` or,
                        // without a modport, as a bare interface name.
                        const bool has_modport = port.type.find('.') != std::string::npos;
                        auto iface = base_type_identifier(port.type);
                        if (iface.empty())
                            continue;
                        if (!has_modport && !index.interface_names.contains(iface))
                            continue;
                        interface_receivers.emplace(module.name + "\n" + port.name,
                                                    std::move(iface));
                    }
                }
                for (const auto& inst : index.instances) {
                    if (inst.parent_module.empty() || inst.instance_name.empty() ||
                        inst.module_name.empty())
                        continue;
                    interface_receivers.emplace(inst.parent_module + "\n" + inst.instance_name,
                                                inst.module_name);
                }
                // A virtual interface handle is a class property, not a module
                // value: `virtual bus_if vif;` inside a driver reaches the same
                // members as the instance it is assigned from.  Keyed by class
                // so `vif` in one class cannot answer for `vif` in another.
                for (const auto& cls : index.classes) {
                    for (const auto& field : cls.fields) {
                        if (field.name.empty() || field.type.empty())
                            continue;
                        // Only the `virtual` spelling: any other field type is a
                        // class or an aggregate, already handled above.
                        if (field.type.rfind("virtual", 0) != 0 ||
                            (field.type.size() > 7 &&
                             syntax_fragment_edge_is_wordlike(field.type[7])))
                            continue;
                        auto iface = base_type_identifier(field.type);
                        if (iface.empty())
                            continue;
                        interface_receivers.emplace(cls.name + "\n" + field.name,
                                                    std::move(iface));
                    }
                }
            }
            const auto it = interface_receivers.find(std::string(module_name) + "\n" +
                                                     std::string(receiver));
            return it == interface_receivers.end() ? nullptr : &it->second;
        }

        /// `bus.gnt`, `tb_bus.drive(...)` — a member reached through an
        /// interface port or instance.  When this shard declares the interface
        /// the member gets the same identity its declaration carries; when the
        /// interface lives in a file this shard never parsed, it gets the
        /// kind-neutral `class_member::` alias that find_references completes,
        /// exactly as a foreign class member does.
        bool try_add_interface_member_reference(const slang::parsing::Token& token,
                                                std::string_view member_name,
                                                std::string_view object_name) {
            if (member_name.empty() || object_name.empty())
                return false;
            if (interface_receivers_ready && interface_receivers.empty())
                return false;
            const std::string* iface = nullptr;
            if (!current_module.empty())
                iface = interface_type_for_receiver(current_module, object_name);
            // Inside a class body the receiver may be a virtual interface
            // property, which no module declares.
            if (!iface && !current_class_bare.empty())
                iface = interface_type_for_receiver(current_class_bare, object_name);
            if (!iface)
                return false;
            if (declared_subroutines.contains(subroutine_scope_key(SubroutineOwnerKind::Interface,
                                                                   *iface, member_name))) {
                add_ref(token, subroutine_symbol_id(SubroutineOwnerKind::Interface, *iface,
                                                    member_name));
                return true;
            }
            scope_key = *iface;
            scope_key += '\n';
            scope_key.append(member_name);
            if (module_values.contains(scope_key)) {
                add_ref(token, symbol_canonical("module_signal", *iface, member_name));
                return true;
            }
            if (index.interface_names.contains(*iface))
                return false; // the interface is here and declares no such member
            add_ref(token, symbol_canonical("class_member", *iface, member_name));
            return true;
        }

        bool try_add_typedef_field_reference(const slang::parsing::Token& token,
                                             std::string_view field_name,
                                             std::string_view object_name) {
            if (current_module.empty() || field_name.empty() || object_name.empty() ||
                module_value_types.empty())
                return false;
            scope_key = current_module;
            scope_key += '\n';
            scope_key += object_name;
            const auto value_it = walked_value_types.find(scope_key);
            const auto indexed_value_it = module_value_types.find(scope_key);
            if (value_it == walked_value_types.end() && indexed_value_it == module_value_types.end())
                return false;
            std::string typedef_scope = value_it != walked_value_types.end()
                                            ? value_it->second
                                            : indexed_value_it->second;
            if (const auto scope_it = unique_typedef_scopes.find(typedef_scope);
                scope_it != unique_typedef_scopes.end())
                typedef_scope = scope_it->second;
            scope_key = typedef_scope;
            scope_key += '\n';
            scope_key.append(field_name);
            if (!typedef_fields.contains(scope_key))
                return false;
            add_ref(token, symbol_canonical("typedef_field", typedef_scope, std::string(field_name)));
            return true;
        }

        void visitToken(slang::parsing::Token token) {
            if (!token || !token.location().valid())
                return;

            // Decide scope before doing any per-token work.  add_ref() already
            // drops out-of-scope tokens, so for an `include`d header -- walked
            // once per includer -- the valueText() copy, the source-text scan
            // behind the member-dot probes, and the scope-keyed lookups below
            // are all computed and thrown away.  The resolver caches per buffer, so this is
            // one hash lookup per token, and accepts() returns true
            // immediately for unrestricted builds.
            //
            // Hoisting only the token path is safe because visitToken() is
            // pure: the walk's context (current_module, walked_value_types,
            // declared_subroutines, visible_type_imports) is maintained by the
            // handle() overloads, which still run over header nodes.  Pruning
            // whole header subtrees would drop that context and break
            // resolution of includer tokens that refer to header declarations.
            if (!file_ids.accepts(index, sm, token))
                return;

            // Classify buffer on first encounter (saves repeated SourceManager
            // queries, each of which takes a lock).
            const uint32_t buf_id = token.location().buffer().getId();
            auto [it, inserted] = buffer_kinds.emplace(buf_id, BufferKind::File);
            if (inserted) {
                it->second = !sm.isMacroLoc(token.location()) ? BufferKind::File
                             : sm.isMacroArgLoc(token.location()) ? BufferKind::MacroArgument
                                                                  : BufferKind::MacroBody;
            }

            // A macro body token is preprocessor output and names nothing at
            // this position (the usage itself is recorded from getMacroRefs()).
            // An argument is text the user typed at the call site, so it is an
            // occurrence in its own right and has to go on to be classified like
            // any other identifier -- otherwise rename silently skips it and
            // leaves the call broken.
            if (it->second == BufferKind::MacroBody)
                return;
            // Reference fallback
            if (!token || token.kind != slang::parsing::TokenKind::Identifier ||
                !token.location().valid())
                return;
            const std::string name(token.valueText());
            if (name.empty())
                return;
            if (classified_tokens.contains(token_key(token)))
                return;
            // The four member-access fallbacks below all key off the same
            // "what's the identifier before the preceding dot, and what type
            // is it" facts.  Compute those once instead of having each
            // fallback redo its own source-text scan and hashmap lookups --
            // on a macro/UVM-heavy file with dense member-access chains
            // (`cfg.something`, `env.agt.drv`, ...) that quadruples work that
            // scales with member-access density for no behavioral benefit.
            const auto object_name = object_before_member_dot(token);
            // `this.member` and `super.member` name a member of a class this walk
            // already knows, but they are not values, so the receiver-type
            // lookups below cannot resolve them and the member would be left as
            // an unresolved `name:` occurrence — invisible to references and
            // rename started from the declaration.
            if ((object_name == "this" || object_name == "super") && !current_class_bare.empty()) {
                const std::string_view owner =
                    object_name == "this" ? std::string_view(current_class_bare)
                                          : std::string_view(current_class_base);
                if (!owner.empty()) {
                    if (declared_subroutines.contains(
                            subroutine_scope_key(SubroutineOwnerKind::Class, owner, name))) {
                        add_ref(token, symbol_canonical("class_method", owner, name));
                        return;
                    }
                    // `this.n` in a method body, the class declared in this file.
                    if (object_name == "this" &&
                        class_fields.contains(current_class + '\n' + name)) {
                        add_ref(token, symbol_canonical("class_field", current_class, name));
                        return;
                    }
                    // The owner's declaration usually lives in another file, so
                    // this shard cannot say which ancestor declares the member.
                    // `class_member::` is the alias find_references completes by
                    // checking the inheritance chain.
                    add_ref(token, symbol_canonical("class_member", owner, name));
                    return;
                }
            }
            if (!object_name.empty()) {
                const auto object_type = current_module_object_type(object_name);
                if (try_add_class_method_reference(token, name, object_name, object_type))
                    return;
                if (try_add_class_field_reference(token, name, object_name, object_type))
                    return;
                if (try_add_typedef_field_reference(token, name, object_name))
                    return;
                if (try_add_nested_typedef_field_reference(token, name))
                    return;
                if (try_add_generate_block_member_reference(token, name, object_name,
                                                           object_type.has_value()))
                    return;
                if (try_add_interface_member_reference(token, name, object_name))
                    return;
                if (try_add_foreign_member_reference(token, name, object_name, object_type))
                    return;
                // Every member-access attempt missed.  The name still belongs to
                // the receiver, not to the enclosing scope, so the unqualified
                // lookups below must not claim it: `dut.g_lane[0].acc` names a
                // signal inside the DUT, and letting the testbench's own `acc`
                // take it makes rename rewrite a different module's signal.
                // The neutral `name:` occurrence is still emitted, so the
                // include and import bridges keep working on this token.
                scope_key = "name:";
                scope_key += name;
                // `vif.drv_cb.addr`: the head is a virtual interface handle, so
                // this is an interface item.  Say so, or the include bridge
                // hands it to a same-named class field.
                RefForm form = RefForm::Plain;
                if (!current_class_bare.empty()) {
                    const auto chain = receiver_chain_before_member_dot(token);
                    if (chain.size() >= 2 &&
                        interface_type_for_receiver(current_class_bare, chain.front()))
                        form = RefForm::ViaInterface;
                }
                add_ref(token, scope_key, form);
                return;
            }
            // `f(.cfg(c))` in a class: the argument's name, not the class's field
            // or the package's class.
            const bool after_dot = follows_dot(token);
            if (after_dot && !current_class.empty()) {
                add_ref(token, "name:" + name);
                return;
            }
            if (!current_class.empty() && type_name_token_ != token_key(token) &&
                !subroutine_locals.contains(name)) {
                scope_key = current_class;
                scope_key += '\n';
                scope_key += name;
                if (class_fields.contains(scope_key)) {
                    add_ref(token, symbol_canonical("class_field", current_class, name));
                    // An out-of-block body is often its own header: the field
                    // asked from the class's header has an unscoped identity,
                    // so keep the `name:` occurrence the include bridge matches.
                    if (in_out_of_block_)
                        add_ref(token, "name:" + name);
                    return;
                }
            }
            if (const auto* generate_scope = generate_scope_for(name)) {
                add_ref(token, symbol_canonical("module_signal", generate_scope->scope, name));
                return;
            }
            if (!current_module.empty()) {
                scope_key = current_module;
                scope_key += '\n';
                scope_key += name;
                if (module_values.contains(scope_key)) {
                    add_ref(token, symbol_canonical("module_signal", current_module, name));
                    return;
                }
            }
            const bool of_class = type_name_token_ != token_key(token) &&
                                  !subroutine_locals.contains(name) && class_declares_member(name);
            if (!after_dot && !of_class) {
                if (!current_package.empty()) {
                    scope_key = current_package;
                    scope_key += '\n';
                    scope_key += name;
                    if (package_values.contains(scope_key)) {
                        add_ref(token, symbol_canonical("package_value", current_package, name));
                        return;
                    }
                    if (const auto type_it = package_type_ids.find(scope_key);
                        type_it != package_type_ids.end()) {
                        add_ref(token, type_it->second);
                        return;
                    }
                }
                if (auto imported_id = imported_type_id_for_unqualified_name(name)) {
                    add_ref(token, *imported_id);
                    return;
                }
                if (const auto type_it = unique_type_ids.find(name); type_it != unique_type_ids.end()) {
                    add_ref(token, type_it->second);
                    return;
                }
                if (const auto enum_it = unique_enum_member_ids.find(name);
                    enum_it != unique_enum_member_ids.end()) {
                    add_ref(token, enum_it->second);
                    return;
                }
            }
            // Nothing this shard knows explains the name, and it sits in a class
            // body that extends something.  The base class is normally declared
            // in a different file, so this shard cannot say which ancestor owns
            // the name -- but it can say which class the use is written in, and
            // find_references() completes the hop by checking that class really
            // derives from the one that declares the member.  Without this,
            // renaming a base-class field silently skips every derived class.
            //
            // Emitted alongside the `name:` occurrence below so the include and
            // import bridges keep working on the same token.
            //
            // Only for an *unqualified* name.  `receiver.member` names a member
            // of the receiver's class, not of the class the line is written in,
            // so aliasing it here would attribute it to the wrong owner; the
            // member-access fallbacks above already own that shape.
            if (current_class_has_base && !current_class_bare.empty() && object_name.empty() &&
                !subroutine_locals.contains(name))
                add_ref(token, symbol_canonical("class_member", current_class_bare, name));

            scope_key = "name:";
            scope_key += name;
            add_ref(token, scope_key);
        }
    };

    CombinedVisitor visitor(index, sm, add_reference, module_values, module_value_types,
                            package_values, class_fields, unique_class_scopes, typedef_fields,
                            unique_typedef_scopes,
                            unique_enum_member_ids, unique_type_ids, package_type_ids,
                            declared_subroutines, module_owner_kind,
                            resolve_subroutine_owner_from_qualified_name,
                            file_ids);
    const auto injected_end = static_cast<std::ptrdiff_t>(index.references.size());
    root.visit(visitor);
    visitor.resolve_deferred_invocations();

    // A value's `generate_label` is what a hierarchical path can address, so an
    // unnamed block has none of its own and its declarations were injected above
    // under the enclosing scope, while its uses carry the block's identity.  Drop
    // the injected occurrence: symbol lookup takes the first at a location, so it
    // made references from the declaration miss every use and made references to
    // a same-named signal of the enclosing named block claim it.
    //
    // The walk normally gives the declaration the block's identity.  It records
    // nothing for a name written in a macro body (`` `define D logic x; ``), so
    // add that occurrence here, at the `define where the injection put it.
    if (!visitor.unnamed_generate_declarators.empty()) {
        using At = std::tuple<SourceFileID, int, int>;
        // Every expansion of a macro declares at the same `define, and a named
        // block or the module may expand it too, each with its own injected
        // occurrence there.  Drop exactly one per unnamed declarator, matched
        // by identity, so theirs survive.
        std::map<std::pair<At, std::string>, int> to_drop;
        std::set<At> declared_at;
        for (const auto& decl : visitor.unnamed_generate_declarators) {
            const auto [line, col] = token_pos_line1_col0(sm, decl.name);
            const At at{file_ids.for_declaration_token(index, sm, decl.name), line, col};
            declared_at.insert(at);
            if (!decl.injected_id.empty())
                ++to_drop[{at, decl.injected_id}];
        }
        const auto begin = index.references.begin();
        const auto end = begin + injected_end;
        index.references.erase(
            std::remove_if(begin, end,
                           [&](const ReferenceEntry& ref) {
                               const auto it = to_drop.find(
                                   {At{ref.file_id, ref.line, ref.col}, ref.symbol_debug});
                               if (it == to_drop.end() || it->second == 0)
                                   return false;
                               --it->second;
                               return true;
                           }),
            end);
        std::set<std::pair<At, std::string>> walked;
        for (const auto& ref : index.references)
            if (declared_at.contains({ref.file_id, ref.line, ref.col}))
                walked.emplace(At{ref.file_id, ref.line, ref.col}, ref.symbol_debug);
        for (const auto& decl : visitor.unnamed_generate_declarators) {
            // Owned by the shard of the file that expands the macro, as the
            // walk's occurrences are.
            if (!file_ids.accepts(index, sm, decl.name))
                continue;
            const auto [line, col] = token_pos_line1_col0(sm, decl.name);
            const At at{file_ids.for_declaration_token(index, sm, decl.name), line, col};
            auto id = symbol_canonical("module_signal", decl.scope, decl.name.valueText());
            if (line <= 0 || !walked.emplace(at, id).second)
                continue;
            add_reference_entry(index, std::string(decl.name.valueText()), std::get<0>(at),
                                std::move(id), line, col);
        }
    }
}
