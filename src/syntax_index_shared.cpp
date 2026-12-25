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
    // The includer's macros are one buffer, whose `line directives name a file each.
    if (sm.getRawFileName(expanded_buffer).starts_with("<unnamed_buffer"))
        return file_id;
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

void collect_macro_references(const slang::syntax::SyntaxTree& tree, SyntaxIndex& index,
                              std::string_view restrict_to_uri) {
    const auto& sm = tree.sourceManager();
    SourceFileIdResolver file_ids;
    if (!restrict_to_uri.empty())
        file_ids.restrict_to_uri(std::string(restrict_to_uri));
    const auto add = [&](std::string_view name, const slang::parsing::Token& token, int skip) {
        if (name.empty())
            return;
        const auto [line, col] = token_pos_line1_col0(sm, token);
        index.macro_references.push_back(
            MacroReference{std::string(name), file_ids.for_token(index, sm, token), line,
                           col + skip, col + skip + int(name.size())});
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
        add(def->name.valueText(), def->name, 0);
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
        add(ref.definition->name.valueText(), token, token.rawText().starts_with('`') ? 1 : 0);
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
                add(name, token, 1);
            });
    }
}
