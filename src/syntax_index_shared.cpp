#include "syntax_index_shared.hpp"
#include "port_order.hpp"
#include "unread_names.hpp"

#include "lsp_position.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <slang/parsing/LexerFacts.h>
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

void index_instances(const HierarchyInstantiationSyntax& hierarchy, SyntaxIndex& index,
                     SourceFileIdResolver& resolver, const slang::SourceManager& sm,
                     const std::string& parent_module) {
    for (const auto* instance : hierarchy.instances) {
        if (!instance)
            continue;
        InstanceEntry entry;
        entry.module_name = std::string(hierarchy.type.valueText());
        entry.parent_module = parent_module;
        if (instance->decl) {
            entry.instance_name = std::string(instance->decl->name.valueText());
            entry.file_id = resolver.for_declaration_token(index, sm, instance->decl->name);
            entry.line = token_pos_line1_col0(sm, instance->decl->name).first;
        }
        entry.start_line = entry.line > 0 ? entry.line - 1 : 0;
        entry.end_line = syntax_end_line0(sm, hierarchy, entry.start_line);
        for (const auto* connection : instance->connections) {
            const auto* named =
                connection ? connection->as_if<NamedPortConnectionSyntax>() : nullptr;
            if (!named)
                continue;
            const auto [line, col] = token_pos_line1_col0(sm, named->name);
            entry.connections.push_back(NamedPortConn{
                .port_name = std::string(named->name.valueText()),
                .signal_name = simple_identifier_from_expr(named->expr),
                .file_id = resolver.for_declaration_token(index, sm, named->name),
                .line = line,
                .col = col,
                .by_name = !named->openParen,
            });
        }
        index.instances.push_back(std::move(entry));
    }
}

bool is_free_identifier(std::string_view name) {
    if (name.starts_with('\\'))
        return name.size() > 1 &&
               std::ranges::all_of(name.substr(1), [](char c) { return c > ' ' && c < '\x7f'; });

    const auto letter = [](char c) {
        return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
    };
    if (name.empty() || !letter(name.front()) || !std::ranges::all_of(name, [&](char c) {
            return letter(c) || std::isdigit(static_cast<unsigned char>(c)) || c == '$';
        }))
        return false;
    using slang::parsing::LexerFacts;
    return !LexerFacts::getKeywordTable(
                LexerFacts::getDefaultKeywordVersion(slang::LanguageVersion::Default))
                ->contains(name);
}

std::vector<SubroutineFormal> subroutine_formals(const FunctionPrototypeSyntax& proto) {
    std::vector<SubroutineFormal> out;
    if (proto.portList) {
        for (const auto* base : proto.portList->ports)
            if (const auto* port = base->as_if<FunctionPortSyntax>())
                out.push_back({port->direction, port->dataType, port->declarator});
        return out;
    }
    const auto* function =
        proto.parent ? proto.parent->as_if<FunctionDeclarationSyntax>() : nullptr;
    if (!function)
        return out;
    for (const auto* item : function->items) {
        const auto* declaration = item->as_if<PortDeclarationSyntax>();
        const auto* header =
            declaration ? declaration->header->as_if<VariablePortHeaderSyntax>() : nullptr;
        if (!header)
            continue;
        for (const auto* declarator : declaration->declarators)
            out.push_back({header->direction, header->dataType, declarator});
    }
    return out;
}

std::vector<FormalEntry> formal_entries(const FunctionPrototypeSyntax& proto) {
    std::vector<FormalEntry> out;
    std::string direction = "input";
    for (const auto& formal : subroutine_formals(proto)) {
        if (formal.direction)
            direction = std::string(formal.direction.valueText());
        out.push_back({std::string(formal.declarator->name.valueText()), direction});
    }
    return out;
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
    //   uses          names::Builder::add()  -> isMacroArgLoc  -> call site
    //
    // A declaration written as a literal inside a macro body therefore belongs
    // to the file that *defined* the macro, matching where its line/col point.
    // Pairing an invocation-site file with a definition-site line/col names a
    // position that exists in neither file.  Use for_token() for uses,
    // which stay attributed to the call site.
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

std::string interface_port_type_text(const slang::syntax::InterfacePortHeaderSyntax& header) {
    std::string text = token_value_text(header.nameOrKeyword);
    if (header.modport && header.modport->member)
        text += "." + token_value_text(header.modport->member);
    return text;
}

PortHeaderFacts port_header_facts(const slang::SourceManager& sm,
                                  const slang::syntax::PortHeaderSyntax& header,
                                  std::string direction) {
    using namespace slang::syntax;
    PortHeaderFacts facts{.direction = std::move(direction)};
    const auto take_direction = [&](const slang::parsing::Token& token) {
        if (auto direction = token_value_text(token); !direction.empty())
            facts.direction = std::move(direction);
    };
    const auto behind = [](std::string keyword, const std::string& type) {
        if (!keyword.empty() && !type.empty())
            keyword += " ";
        return keyword + type;
    };
    const DataTypeSyntax* type = nullptr;
    std::string net_kind;
    if (const auto* variable = header.as_if<VariablePortHeaderSyntax>()) {
        take_direction(variable->direction);
        type = variable->dataType;
    } else if (const auto* net = header.as_if<NetPortHeaderSyntax>()) {
        // slang has the net kind and the data type apart: `wire` and `[5:0]`.  `type`
        // is the second, for display.
        take_direction(net->direction);
        type = net->dataType;
        net_kind = token_value_text(net->netType);
    } else if (const auto* iface = header.as_if<InterfacePortHeaderSyntax>()) {
        facts.type = interface_port_type_text(*iface);
    }
    if (!type)
        return facts;
    const bool implicit = type->kind == SyntaxKind::ImplicitType;
    auto& signal = facts.signal_type = render_type(sm, *type);
    facts.type = signal.text();
    // `output var [5:0] a` is of `logic`.
    facts.decl_type = behind(!net_kind.empty() ? net_kind : implicit ? "logic" : "", facts.type);
    // Only a net can be connected to an `inout`.  For any other port the signal is a
    // variable, even where the port is a net.
    if (facts.direction == "inout")
        signal.name = behind("wire", signal.name);
    else if (implicit)
        signal.name = behind("logic", signal.name);
    else if (type->kind == SyntaxKind::RegType && signal.name.starts_with("reg"))
        signal.name.replace(0, 3, "logic");
    return facts;
}

PortHeaderFacts ansi_port_header_facts(const slang::SourceManager& sm,
                                       const slang::syntax::PortHeaderSyntax& header,
                                       const PortHeaderFacts& before) {
    using namespace slang::syntax;
    const auto* variable = header.as_if<VariablePortHeaderSyntax>();
    const auto* net = header.as_if<NetPortHeaderSyntax>();
    const auto* type = variable ? variable->dataType.get() : net ? net->dataType.get() : nullptr;
    // Only a name.  A type that is not written is a placeholder token.
    if (const auto first = header.getFirstToken();
        type && (!first || first.kind == slang::parsing::TokenKind::Placeholder))
        return before;
    // `my_bus b` can be an interface port, which has no direction.
    const bool inherits = type && type->kind != SyntaxKind::NamedType;
    return port_header_facts(sm, header, inherits ? before.direction : "unknown");
}

std::string parameter_port_keyword(const slang::parsing::Token& keyword, std::string before) {
    auto written = token_value_text(keyword);
    return written.empty() ? std::move(before) : std::move(written);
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

    // `4'h3` is three tokens and one number.
    if (std::string_view("dDbBoOhH").find(prev) != std::string_view::npos) {
        auto before = previous.substr(0, previous.size() - 1);
        if (before.ends_with('s') || before.ends_with('S'))
            before.remove_suffix(1);
        if (before.ends_with('\''))
            return false;
    }

    // What is needed for readable declaration text where the source writes nothing,
    // or a macro does:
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

/// The macro call the source writes that @p token comes from, through every macro that
/// one calls; nothing for a token that is written itself.
static std::optional<slang::SourceRange> written_call(const slang::SourceManager& sm,
                                                      const slang::parsing::Token& token) {
    std::optional<slang::SourceRange> call;
    for (auto at = token.location(); sm.isMacroLoc(at); at = call->start())
        call = sm.getExpansionRange(at);
    return call;
}

namespace {

using TokenIterator = slang::syntax::SyntaxNode::token_iterator;

/// The tokens from @p from to @p to as the user spells them, a macro call as the call.
/// @p inside: they are behind others of their node.
std::string render_as_written(const slang::SourceManager& sm, TokenIterator from, TokenIterator to,
                              bool inside = false) {
    std::string text;
    const auto append = [&](std::string_view fragment, bool set_apart) {
        if (!text.empty() && !fragment.empty() &&
            (set_apart || syntax_needs_space_between_fragments(text, fragment)))
            text += ' ';
        text += fragment;
    };
    // Once, however many tokens it expands to.
    std::optional<slang::SourceRange> written;
    const auto append_call = [&](slang::SourceRange call) {
        if (written && written->start().buffer() == call.start().buffer() &&
            written->start() <= call.start() && call.start() < written->end())
            return;
        written = call;
        const auto source = sm.getSourceText(call.start().buffer());
        const auto start = std::min(call.start().offset(), source.size());
        const auto end = std::clamp(call.end().offset(), start, source.size());
        append(source.substr(start, end - start),
               start > 0 && std::isspace(static_cast<unsigned char>(source[start - 1])));
    };
    for (; from != to; ++from) {
        const auto token = *from;
        if (!token)
            continue;
        // A call that expands to nothing, or of a macro nobody defines, is only here. In
        // front of the first token it is not the node's.
        if (inside) {
            for (const auto& trivia : token.trivia()) {
                const auto* directive = trivia.kind == slang::parsing::TriviaKind::Directive
                                            ? trivia.syntax()
                                            : nullptr;
                if (directive && directive->kind == slang::syntax::SyntaxKind::MacroUsage &&
                    !sm.isMacroLoc(directive->sourceRange().start()))
                    append_call(directive->sourceRange());
            }
        }
        inside = true;
        if (token.isMissing())
            continue;
        if (const auto call = written_call(sm, token))
            append_call(*call);
        else
            append(token.rawText(),
                   !token.trivia().empty() &&
                       token.trivia().back().kind != slang::parsing::TriviaKind::Directive);
    }
    return trim_copy(std::move(text));
}

/// The same tokens themselves, never the call they come from.
std::string render_expanded(TokenIterator from, TokenIterator to) {
    std::string text;
    for (; from != to; ++from) {
        const auto token = *from;
        if (!token || token.isMissing())
            continue;
        const std::string fragment(token.rawText());
        if (fragment.empty())
            continue;
        if (!text.empty() &&
            (!token.trivia().empty() || syntax_needs_space_between_fragments(text, fragment)))
            text += ' ';
        text += fragment;
    }
    return trim_copy(std::move(text));
}

/// Whether @p text, of the tokens from @p first on, is that of a declaration a macro made.
bool made_by_macro(const slang::SourceManager& sm, std::string_view text,
                   const slang::parsing::Token& first) {
    // Cheap gate first: this runs for every declaration in every shard, and
    // isMacroLoc() is a locked buffer lookup.  A declaration a macro body
    // created always renders as the invocation, which starts with a backtick,
    // so only those few need the exact check.
    return text.starts_with('`') && first && first.location().valid() &&
           sm.isMacroLoc(first.location());
}

/// The first packed dimension of @p type, or null.
const slang::syntax::SyntaxNode* first_packed_dimension(const slang::syntax::DataTypeSyntax& type) {
    using namespace slang::syntax;
    const auto first = [](const auto& list) -> const SyntaxNode* {
        return list.empty() ? nullptr : list[0];
    };
    if (const auto* integer = type.as_if<IntegerTypeSyntax>())
        return first(integer->dimensions);
    if (const auto* implicit = type.as_if<ImplicitTypeSyntax>())
        return first(implicit->dimensions);
    if (const auto* record = type.as_if<StructUnionTypeSyntax>())
        return first(record->dimensions);
    if (const auto* list = type.as_if<EnumTypeSyntax>())
        return first(list->dimensions);
    // `pkg::state_t [3:0]` is read as a name with selects.
    const auto* named = type.as_if<NamedTypeSyntax>();
    const NameSyntax* name = named ? named->name.get() : nullptr;
    while (const auto* scoped = name ? name->as_if<ScopedNameSyntax>() : nullptr)
        name = scoped->right;
    const auto* selected = name ? name->as_if<IdentifierSelectNameSyntax>() : nullptr;
    return selected ? first(selected->selectors) : nullptr;
}

} // namespace

std::string render_syntax_node_text(const slang::SourceManager& sm,
                                    const slang::syntax::SyntaxNode& node) {
    return render_as_written(sm, node.tokens_begin(), node.tokens_end());
}

std::string render_syntax_node_text_expanded(const slang::syntax::SyntaxNode& node) {
    return render_expanded(node.tokens_begin(), node.tokens_end());
}

std::string render_declaration_type_text(const slang::SourceManager& sm,
                                         const slang::syntax::SyntaxNode& node) {
    auto text = render_syntax_node_text(sm, node);
    return made_by_macro(sm, text, node.getFirstToken()) ? render_syntax_node_text_expanded(node)
                                                         : text;
}

TypeText render_type(const slang::SourceManager& sm, const slang::syntax::DataTypeSyntax& type) {
    const auto begin = type.tokens_begin(), end = type.tokens_end();
    auto split = end;
    if (const auto* dimension = first_packed_dimension(type)) {
        const auto open = dimension->getFirstToken();
        slang::parsing::Token before;
        for (split = begin; split != end && (*split).location() != open.location(); ++split)
            before = *split;
        if (const auto call = written_call(sm, open);
            call && before && written_call(sm, before) == call &&
            !sm.isMacroLoc(type.getFirstToken().location()))
            split = end;
    }
    TypeText parts{render_as_written(sm, begin, split), {}};
    parts.packed = render_as_written(sm, split, end, split != begin);
    if (made_by_macro(sm, parts.name.empty() ? parts.packed : parts.name, type.getFirstToken()))
        parts = {render_expanded(begin, split), render_expanded(split, end)};
    return parts;
}

std::string with_declarator_dimensions(const slang::SourceManager& sm, std::string type,
                                       const slang::syntax::DeclaratorSyntax& declarator) {
    // A port header owns the shared packed type while each declarator owns its
    // unpacked dimensions:
    //
    //     input logic [1:0] a [7:0], b [3:0];
    //           ^^^^^^^^^^^ shared header type
    //                         ^^^^^  ^^^^^ per-declarator dimensions
    //
    // The syntax index is used by hover's fast path, so it must retain those
    // dimensions; otherwise hover only shows "input logic [1:0]".
    for (const auto* dimension : declarator.dimensions) {
        if (!dimension)
            continue;

        const auto rendered = render_declaration_type_text(sm, *dimension);
        if (rendered.empty())
            continue;

        type += (type.empty() ? "" : " ") + rendered;
    }
    return type;
}

std::string render_declaration_value_text(const slang::SourceManager& sm,
                                          const slang::syntax::SyntaxNode& node,
                                          const slang::parsing::Token& name) {
    return sm.isMacroLoc(name.location()) ? render_syntax_node_text_expanded(node)
                                          : render_syntax_node_text(sm, node);
}

std::string base_class_lookup_name(std::string_view base_class) {
    auto name = base_class.substr(0, base_class.find('#'));
    if (const auto scope = name.rfind("::"); scope != std::string_view::npos)
        name = name.substr(scope + 2);
    return trim_copy(std::string(name));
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
    // From the text, not the tree: a macro has one name in all of the project,
    // and a tree lacks the places in a branch that is switched off, in the text of
    // a `define nothing uses, and of a macro that another file defines.
    const auto buffers = tree.getSourceBufferIds();
    std::unordered_set<SourceFileID> seen;
    for (const auto buffer : sm.getAllBuffers()) {
        // An open file can stand ready there that nothing `include`s.
        if (!sm.getIncludedFrom(buffer).valid() && std::ranges::find(buffers, buffer) == buffers.end())
            continue;
        const slang::SourceLocation start(buffer, 0);
        if (!sm.isFileLoc(start) || !file_ids.accepts(index, sm, start))
            continue;
        const auto file = file_ids.for_location(index, sm, start);
        if (!seen.insert(file).second)
            continue;
        auto text = sm.getSourceText(buffer);
        while (text.ends_with('\0'))
            text.remove_suffix(1);
        int line = 1;
        size_t line_start = 0, counted = 0;
        names::each_macro(text, [&](const names::MacroPlace& at) -> size_t {
            const auto between = text.substr(counted, at.offset - counted);
            if (const auto lines = std::ranges::count(between, '\n')) {
                line += int(lines);
                line_start = counted + between.rfind('\n') + 1;
            }
            counted = at.offset;
            const auto col = int(lsp_column_width(text.substr(line_start, at.offset - line_start)));
            index.macro_references.push_back(MacroReference{
                std::string(at.name), file, line, col, col + int(at.name.size()),
                at.defines});
            return 0;
        });
    }
}
