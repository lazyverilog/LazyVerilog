#include "signature_help.hpp"
#include "../lsp_position.hpp"
#include "../syntax_index_shared.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <memory>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <variant>

using namespace slang;
using namespace slang::syntax;

namespace {

struct CallContext {
    std::string name;
    std::variant<int, std::string> active{0};
    bool is_module_param{false};
    // Offset of the callee name in the prefix, and whether a `::` qualifier
    // precedes it.  A qualified callee names one specific subroutine, so it must
    // not be matched by bare name against the whole file.
    size_t name_offset{0};
    bool is_scoped{false};
    // `handle.method(` — a call through an object, not a named port connection.
    // The callee names a member of the receiver's type, so it is resolved the way
    // a qualified call is: by asking the analyzer which declaration is meant.
    bool is_member_call{false};
    // `new(` — every class has one, so the name alone never says which.
    bool is_constructor() const { return name == "new"; }
};

struct ParamInfo {
    std::string name;
    std::string direction;
    std::string type;
    std::string default_value;
};

struct SubroutineInfo {
    std::string kind;
    std::string return_type;
    std::vector<ParamInfo> args;
};

static bool same_signature(const SubroutineInfo& lhs, const SubroutineInfo& rhs) {
    if (lhs.kind != rhs.kind || lhs.return_type != rhs.return_type ||
        lhs.args.size() != rhs.args.size())
        return false;
    for (size_t i = 0; i < lhs.args.size(); ++i) {
        const auto& a = lhs.args[i];
        const auto& b = rhs.args[i];
        if (a.name != b.name || a.direction != b.direction || a.type != b.type ||
            a.default_value != b.default_value)
            return false;
    }
    return true;
}

static std::string token_text(const parsing::Token& token) {
    return token ? std::string(token.valueText()) : std::string{};
}

static std::string name_text(const NameSyntax& name) {
    if (const auto* ident = name.as_if<IdentifierNameSyntax>())
        return token_text(ident->identifier);
    return trim_copy(name.toString());
}


static size_t skip_space_before(std::string_view text, size_t end) {
    while (end > 0 && std::isspace((unsigned char)text[end - 1]))
        --end;
    return end;
}

/// The identifier ending at @p end, whitespace skipped; empty when there is none.
static std::string_view ident_before(std::string_view text, size_t end) {
    end = skip_space_before(text, end);
    size_t start = end;
    while (start > 0 && is_identifier_char(text[start - 1]))
        --start;
    return text.substr(start, end - start);
}

/// @p text with strings and comments turned into spaces, so what they contain
/// cannot be read as the brackets and commas of a call.  Offsets are kept.  One
/// still open at the end is the one being typed.
static std::string blank_strings_and_comments(std::string text) {
    const auto blank = [&](size_t from, size_t to) {
        for (size_t i = from; i < to; ++i)
            if (text[i] != '\n')
                text[i] = ' ';
    };
    const size_t size = text.size();
    for (size_t i = 0; i < size;) {
        const size_t start = i;
        if (text[i] == '"') {
            // A string ends with its line unless the line is continued.
            for (++i; i < size && text[i] != '"' && text[i] != '\n'; ++i)
                if (text[i] == '\\')
                    ++i;
            i = std::min(i + 1, size);
            blank(start, i);
        } else if (text.compare(i, 2, "//") == 0) {
            i = std::min(text.find('\n', i), size);
            blank(start, i);
        } else if (text.compare(i, 2, "/*") == 0) {
            const size_t close = text.find("*/", i + 2);
            i = close == std::string::npos ? size : close + 2;
            blank(start, i);
        } else {
            // "\"" and "`\"" outside a string belong to a macro body or an
            // escaped identifier; neither opens a string here.
            i += (text[i] == '\\' || text[i] == '`') && i + 1 < size ? 2 : 1;
        }
    }
    return text;
}

/// The call the end of @p prefix is in the argument list of.  @p prefix has its
/// strings and comments blanked.
static std::optional<CallContext> find_call_context(std::string_view prefix) {
    int depth = 0;
    int active = 0;
    std::optional<std::string> named_port;
    for (size_t pos = prefix.size(); pos > 0; --pos) {
        const char c = prefix[pos - 1];
        if (c == ')' || c == ']' || c == '}') {
            ++depth;
            continue;
        }
        if (depth > 0) {
            if (c == '(' || c == '[' || c == '{')
                --depth;
            continue;
        }
        if (c == ',') {
            if (!named_port)
                ++active;
            continue;
        }
        // No argument list holds a `;`: the call before it is unfinished code.
        if (c == ';')
            return std::nullopt;
        if (c != '(' && c != '[' && c != '{')
            continue;

        const bool module_param =
            c == '(' && [&] {
                const size_t end = skip_space_before(prefix, pos - 1);
                return end > 0 && prefix[end - 1] == '#';
            }();
        const size_t callee_end =
            module_param ? skip_space_before(prefix, pos - 1) - 1 : pos - 1;
        const auto name = c == '(' ? ident_before(prefix, callee_end) : std::string_view{};
        if (name.empty()) {
            // `#(.W(8))` after nothing is a delay or a stray list.
            if (module_param)
                return std::nullopt;
            // A bracket inside one argument (`f(a, {b, |`, `f(a, (b + |`): the
            // commas so far were its own.
            active = 0;
            named_port.reset();
            continue;
        }

        const size_t name_start = size_t(name.data() - prefix.data());
        const size_t before = skip_space_before(prefix, name_start);
        const bool dotted = before > 0 && prefix[before - 1] == '.';
        if (dotted && !module_param) {
            // `.port(sig)` in an instantiation has nothing before the dot;
            // `obj.method(` has the receiver.
            const size_t receiver = skip_space_before(prefix, before - 1);
            if (receiver == 0 ||
                !(is_identifier_char(prefix[receiver - 1]) || prefix[receiver - 1] == ']' ||
                  prefix[receiver - 1] == ')')) {
                if (!named_port)
                    named_port = std::string(name);
                continue;
            }
        }
        CallContext ctx;
        ctx.name = std::string(name);
        if (named_port)
            ctx.active = *named_port;
        else
            ctx.active = active;
        ctx.is_module_param = module_param;
        ctx.name_offset = name_start;
        ctx.is_scoped = before >= 2 && prefix.compare(before - 2, 2, "::") == 0;
        ctx.is_member_call = dotted;
        return ctx;
    }
    return std::nullopt;
}

static SubroutineInfo subroutine_info_from_prototype(const FunctionPrototypeSyntax& prototype) {
    SubroutineInfo info;
    info.kind = prototype.keyword.kind == parsing::TokenKind::TaskKeyword ? "task" : "function";
    if (info.kind == "function")
        info.return_type = trim_copy(prototype.returnType->toString());
    if (prototype.portList) {
        for (const auto* port_base : prototype.portList->ports) {
            const auto* port = port_base ? port_base->as_if<FunctionPortSyntax>() : nullptr;
            if (!port || !port->declarator)
                continue;
            ParamInfo param;
            param.name = token_text(port->declarator->name);
            param.direction = token_text(port->direction);
            if (port->dataType)
                param.type = trim_copy(port->dataType->toString());
            if (port->declarator->initializer)
                param.default_value = trim_copy(port->declarator->initializer->expr->toString());
            if (!param.name.empty())
                info.args.push_back(std::move(param));
        }
    }
    return info;
}

static SubroutineInfo subroutine_info_from_declaration(const FunctionDeclarationSyntax& node) {
    SubroutineInfo info;
    info.kind = node.kind == SyntaxKind::TaskDeclaration ? "task" : "function";
    if (info.kind == "function")
        info.return_type = trim_copy(node.prototype->returnType->toString());

    if (node.prototype->portList) {
        for (const auto* port_base : node.prototype->portList->ports) {
            const auto* port = port_base ? port_base->as_if<FunctionPortSyntax>() : nullptr;
            if (!port || !port->declarator)
                continue;
            ParamInfo param;
            param.name = token_text(port->declarator->name);
            param.direction = token_text(port->direction);
            if (port->dataType)
                param.type = trim_copy(port->dataType->toString());
            if (port->declarator->initializer)
                param.default_value = trim_copy(port->declarator->initializer->expr->toString());
            if (!param.name.empty())
                info.args.push_back(std::move(param));
        }
    }
    return info;
}

static std::optional<SubroutineInfo> subroutine_from_tree(const SyntaxTree& tree,
                                                          const std::string& name) {
    struct Visitor : public SyntaxVisitor<Visitor> {
        const std::string& name;
        std::optional<SubroutineInfo> result;
        // Every class declares its own `new`, so a bare-name match would answer
        // a constructor call with whichever class happens to come first in the
        // file.  Which one a call means depends on the type being constructed,
        // which this text-driven provider cannot resolve.  Candidates that all
        // render the same signature are still safe to show -- UVM's factory
        // macros give every class an identical `create`, for instance -- so
        // only genuinely differing candidates make the name ambiguous.
        bool ambiguous{false};

        explicit Visitor(const std::string& name) : name(name) {}

        void handle(const FunctionDeclarationSyntax& node) {
            if (ambiguous || name_text(*node.prototype->name) != name)
                return;

            consider(subroutine_info_from_declaration(node));
        }

        // `extern task one(int x);` -- its out-of-body definition is spelled
        // `k::one`, so the prototype is the declaration the bare name matches.
        void handle(const ClassMethodPrototypeSyntax& node) {
            if (ambiguous || !node.prototype || !node.prototype->name ||
                name_text(*node.prototype->name) != name)
                return;
            consider(subroutine_info_from_prototype(*node.prototype));
        }

        void consider(SubroutineInfo info) {
            if (result && !same_signature(*result, info)) {
                ambiguous = true;
                result.reset();
                return;
            }
            result = std::move(info);
        }
    };

    Visitor visitor(name);
    tree.root().visit(visitor);
    return visitor.result;
}

/// The subroutine @p name declared at @p line / @p col (both 0-based), if any.
///
/// Used where the name alone is ambiguous but go-to-definition already knows
/// which declaration the call means.  One written by a macro is where the
/// macro's body spells it, which is in another file (@p other_uri) when a
/// header defines the macro.
static std::optional<SubroutineInfo>
subroutine_at_declaration(const SyntaxTree& tree, std::string_view name, int line, int col,
                          const std::string& other_uri = {}) {
    struct Visitor : public SyntaxVisitor<Visitor> {
        const SourceManager& sm;
        std::string_view name;
        int line;
        int col;
        const std::string& other_uri;
        std::optional<SubroutineInfo> result;

        Visitor(const SourceManager& sm, std::string_view name, int line, int col,
                const std::string& other_uri)
            : sm(sm), name(name), line(line), col(col), other_uri(other_uri) {}

        /// Whether @p name spells its subroutine at the requested position.  An
        /// out-of-body definition is written `base_c::bump`, so the token that
        /// names the method is the last one, not the first.
        bool names_position(const NameSyntax& declared) const {
            const auto* scoped = declared.as_if<ScopedNameSyntax>();
            const auto token = scoped && scoped->right ? scoped->right->getFirstToken()
                                                       : declared.getFirstToken();
            if (!token || token.valueText() != name)
                return false;
            if (token_pos_line0_col0(sm, token) != std::pair(line, col))
                return false;
            return other_uri.empty() ||
                   uri_from_source_buffer(sm, token_true_origin_location(sm, token).buffer()) ==
                       other_uri;
        }

        void handle(const FunctionDeclarationSyntax& node) {
            if (result || !node.prototype || !node.prototype->name)
                return;
            if (!names_position(*node.prototype->name))
                return;
            result = subroutine_info_from_declaration(node);
        }

        // `extern function void bump(int amount);` is where go-to-definition
        // lands for an extern-style method, and it carries the formals.
        void handle(const ClassMethodPrototypeSyntax& node) {
            if (result || !node.prototype || !node.prototype->name)
                return;
            if (!names_position(*node.prototype->name))
                return;
            result = subroutine_info_from_prototype(*node.prototype);
        }
    };

    Visitor visitor(tree.sourceManager(), name, line, col, other_uri);
    tree.root().visit(visitor);
    return visitor.result;
}

static std::optional<std::vector<ParamInfo>> module_params_from_tree(const SyntaxTree& tree,
                                                                     const std::string& name) {
    struct Visitor : public SyntaxVisitor<Visitor> {
        const std::string& name;
        std::optional<std::vector<ParamInfo>> result;

        explicit Visitor(const std::string& name) : name(name) {}

        void handle(const ModuleDeclarationSyntax& node) {
            if (result || token_text(node.header->name) != name)
                return;
            std::vector<ParamInfo> params;
            if (node.header->parameters) {
                for (const auto* base : node.header->parameters->declarations) {
                    const auto* parameter =
                        base ? base->as_if<ParameterDeclarationSyntax>() : nullptr;
                    if (!parameter)
                        continue;
                    const auto type = trim_copy(parameter->type->toString());
                    for (const auto* decl : parameter->declarators) {
                        if (!decl)
                            continue;
                        ParamInfo param;
                        param.name = token_text(decl->name);
                        param.type = type;
                        if (!param.name.empty())
                            params.push_back(std::move(param));
                    }
                }
            }
            if (!params.empty())
                result = std::move(params);
        }
    };

    Visitor visitor(name);
    tree.root().visit(visitor);
    return visitor.result;
}

static std::optional<std::vector<ParamInfo>> module_params_from_module(const ModuleEntry& module) {
    std::vector<ParamInfo> params;
    for (const auto& port : module.ports) {
        if (port.direction != "parameter" && port.direction != "localparam")
            continue;
        params.push_back(ParamInfo{.name = port.name,
                                   .direction = port.direction,
                                   .type = port.type,
                                   .default_value = port.default_value});
    }
    if (params.empty())
        return std::nullopt;
    return params;
}

static std::optional<std::vector<ParamInfo>> module_params_from_snapshot(
    const ProjectIndexSnapshot& index, const std::string& name) {
    const auto it = index.module_by_name.find(name);
    if (it == index.module_by_name.end() || !it->second.shard ||
        it->second.module_index >= it->second.shard->modules.size())
        return std::nullopt;
    return module_params_from_module(it->second.shard->modules[it->second.module_index]);
}



/// The cross-file layers, gathered once per request.
///
/// Each of these used to be fetched inside whichever helper needed it, and a
/// single request reaches two or three of them: the method lookup and the
/// package-subroutine lookup both run when the first misses, and the module
/// parameter fallback runs after both.  `opened_file_index_shards()` builds a
/// fresh vector every call -- a state pointer and a URI copy per open buffer,
/// behind map_mutex_ -- so the merge was rebuilt two or three times to answer
/// one keystroke's worth of signature help, which fires on every '(' and ','.
///
/// src/AGENTS.md states the rule directly: other-open-buffer dynamic indexes
/// are request-path data, and handlers must not rebuild the same
/// all-open-buffer merge for every request.
struct CrossFileLayers {
    std::shared_ptr<const std::vector<OpenIndexShard>> opened;
    std::shared_ptr<const ProjectIndexSnapshot> project;

    static CrossFileLayers gather(const Analyzer& analyzer, const std::string& current_uri) {
        return CrossFileLayers{analyzer.opened_file_index_shards(current_uri),
                               analyzer.project_index_snapshot()};
    }
};

static std::optional<std::vector<ParamInfo>> find_module_params(const CrossFileLayers& layers,
                                                                const SyntaxTree& current_tree,
                                                                std::string_view from_path,
                                                                const std::string& name) {
    if (auto found = module_params_from_tree(current_tree, name))
        return found;
    if (layers.project) {
        if (auto found = module_params_from_snapshot(*layers.project, name))
            return found;
    }
    // Then the open buffers, for a module no filelist carries (no
    // lazyverilog.toml, or a file not yet in the .f).  Nearest first, ties by
    // path, because the shards arrive in hash order.
    if (!layers.opened)
        return std::nullopt;
    const ModuleEntry* best = nullptr;
    PathProximityScore best_score;
    std::string_view best_path;
    for (const auto& shard : *layers.opened) {
        if (!shard.index || !shard.state)
            continue;
        const std::string_view path = shard.state->normalized_path;
        for (const auto& module : shard.index->modules) {
            if (module.name != name)
                continue;
            const auto score = path_proximity_score(from_path, path);
            if (!best || score > best_score || (score == best_score && path < best_path)) {
                best = &module;
                best_score = score;
                best_path = path;
            }
            break;
        }
    }
    return best ? module_params_from_module(*best) : std::nullopt;
}

// ── Subroutines declared outside the current document ────────────────────────
//
// A call to a function in an imported package is the ordinary case, and the
// declaring file is usually closed.  Closed project files deliberately keep no
// AST (see the index architecture rules), so the shard's pre-rendered
// `signature` is the only description of that declaration available here.
// Recover the structured parameter list from it rather than re-parsing the file.

/// Split on commas that sit outside any bracket group, so a parameterized type
/// such as `my_cls#(1,2) handle` stays one argument.
static std::vector<std::string> split_top_level_commas(std::string_view text) {
    std::vector<std::string> parts;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '(' || c == '[' || c == '{')
            ++depth;
        else if (c == ')' || c == ']' || c == '}')
            --depth;
        else if (c == ',' && depth == 0) {
            parts.push_back(std::string(text.substr(start, i - start)));
            start = i + 1;
        }
    }
    parts.push_back(std::string(text.substr(start)));
    return parts;
}

/// `input bit [7:0] addr = 8'h0` -> direction/type/name/default.
///
/// The declared name is the last identifier before any unpacked dimensions, so
/// the split is done from the right; everything left of it is the direction and
/// type exactly as the source spelled them.
static ParamInfo parse_arg_text(const std::string& raw) {
    ParamInfo info;
    std::string text = trim_copy(std::string(raw));

    // Default value first: everything after a top-level '='.
    int depth = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '(' || c == '[' || c == '{')
            ++depth;
        else if (c == ')' || c == ']' || c == '}')
            --depth;
        else if (c == '=' && depth == 0) {
            info.default_value = trim_copy(std::string(std::string_view(text).substr(i + 1)));
            text = trim_copy(std::string(std::string_view(text).substr(0, i)));
            break;
        }
    }

    // Trailing unpacked dimensions belong to the type, not the name.
    std::string trailing_dims;
    while (!text.empty() && text.back() == ']') {
        const size_t open = text.rfind('[');
        if (open == std::string::npos)
            break;
        trailing_dims = text.substr(open) + trailing_dims;
        text = trim_copy(std::string(std::string_view(text).substr(0, open)));
    }

    size_t end = text.size();
    while (end > 0 && is_identifier_char(text[end - 1]))
        --end;
    info.name = text.substr(end);
    std::string lead = trim_copy(std::string(std::string_view(text).substr(0, end)));

    static const char* kDirections[] = {"input", "output", "inout", "ref", nullptr};
    for (int i = 0; kDirections[i]; ++i) {
        const std::string dir = kDirections[i];
        if (lead.rfind(dir, 0) == 0 &&
            (lead.size() == dir.size() || std::isspace((unsigned char)lead[dir.size()]))) {
            info.direction = dir;
            lead = trim_copy(lead.substr(dir.size()));
            break;
        }
    }
    info.type = lead + trailing_dims;
    return info;
}

/// Rebuild a SubroutineInfo from the shard's rendered signature, which
/// make_subroutine_signature() produced as
/// "```\n[function <ret>|task] <name>(<ports>)\n```".
static std::optional<SubroutineInfo> subroutine_from_index_signature(const std::string& signature,
                                                                      const std::string& name) {
    std::string body = signature;
    const std::string fence = "```";
    if (body.rfind(fence, 0) == 0)
        body = body.substr(fence.size());
    if (body.size() >= fence.size() && body.compare(body.size() - fence.size(), fence.size(),
                                                    fence) == 0)
        body = body.substr(0, body.size() - fence.size());
    // The port list is rendered one argument per line for readability; commas
    // still separate them, so newlines can collapse to spaces.
    std::replace(body.begin(), body.end(), '\n', ' ');
    body = trim_copy(std::string(body));

    const size_t open = body.find('(');
    std::string header = trim_copy(std::string(open == std::string::npos ? body : body.substr(0, open)));
    std::string ports;
    if (open != std::string::npos) {
        const size_t close = body.rfind(')');
        if (close == std::string::npos || close < open)
            return std::nullopt;
        ports = trim_copy(std::string(body.substr(open + 1, close - open - 1)));
    }

    SubroutineInfo info;
    if (header.rfind("function", 0) == 0)
        info.kind = "function";
    else if (header.rfind("task", 0) == 0)
        info.kind = "task";
    else
        return std::nullopt;

    // Strip the keyword and the trailing declared name; what remains is the
    // return type ("" for a task).
    header = trim_copy(header.substr(info.kind.size()));
    if (header.size() >= name.size() &&
        header.compare(header.size() - name.size(), name.size(), name) == 0)
        header = trim_copy(header.substr(0, header.size() - name.size()));
    info.return_type = header;

    if (!ports.empty()) {
        for (const auto& part : split_top_level_commas(ports)) {
            const std::string trimmed = trim_copy(std::string(part));
            if (!trimmed.empty())
                info.args.push_back(parse_arg_text(trimmed));
        }
    }
    return info;
}

/// The one subroutine named @p name across a shard, or nothing when the shard
/// holds several that would render differently.  Same discipline as the
/// current-file visitor: an ambiguous name is not worth a guess.
static void collect_subroutine_from_shard(const SyntaxIndex& index, const std::string& name,
                                          std::optional<SubroutineInfo>& result,
                                          bool& ambiguous) {
    for (const auto& value : index.values) {
        if (ambiguous)
            return;
        if (value.name != name || value.signature.empty())
            continue;
        if (value.kind != "function" && value.kind != "task")
            continue;
        auto parsed = subroutine_from_index_signature(value.signature, name);
        if (!parsed)
            continue;
        if (!result)
            result = std::move(parsed);
        else if (!same_signature(*result, *parsed))
            ambiguous = true;
    }
}

static std::optional<SubroutineInfo> find_subroutine_outside_document(
    const CrossFileLayers& layers, const std::string& name) {
    std::optional<SubroutineInfo> result;
    bool ambiguous = false;
    if (layers.opened) {
        for (const auto& shard : *layers.opened) {
            if (shard.index)
                collect_subroutine_from_shard(*shard.index, name, result, ambiguous);
        }
    }
    if (const auto& project = layers.project) {
        for (const auto& shard : project->shards) {
            if (shard.index)
                collect_subroutine_from_shard(*shard.index, name, result, ambiguous);
        }
    }
    if (ambiguous)
        return std::nullopt;
    return result;
}

/// The class method @p name declared at @p line (0-based) / @p col of @p uri,
/// described from whichever shard indexed that file.
///
/// A closed project file keeps no AST, so `MethodEntry::params` is the only
/// place its formals survive.  This is the class-method counterpart of
/// find_subroutine_outside_document(), which reads ValueEntry::signature for
/// module- and package-level subroutines.
static std::optional<SubroutineInfo> method_at_index_declaration(const SyntaxIndex& index,
                                                                 const std::string& shard_uri,
                                                                 const std::string& name,
                                                                 const std::string& uri, int line,
                                                                 int col) {
    for (const auto& cls : index.classes) {
        for (const auto& method : cls.methods) {
            // MethodEntry lines are 1-based; an LSP location is 0-based.
            if (method.line != line + 1 || method.col != col || method.name != name)
                continue;
            const std::string method_uri = index.source_uri(method.file_id);
            const std::string& actual = method_uri.empty() ? shard_uri : method_uri;
            if (actual != uri)
                continue;

            SubroutineInfo info;
            info.kind = method.is_task ? "task" : "function";
            info.return_type = method.return_type;
            std::string ports = trim_copy(std::string(method.params));
            if (ports.size() >= 2 && ports.front() == '(' && ports.back() == ')')
                ports = trim_copy(ports.substr(1, ports.size() - 2));
            if (!ports.empty()) {
                for (const auto& part : split_top_level_commas(ports)) {
                    const std::string trimmed = trim_copy(std::string(part));
                    if (!trimmed.empty())
                        info.args.push_back(parse_arg_text(trimmed));
                }
            }
            return info;
        }
    }
    return std::nullopt;
}

/// Package- or module-level subroutine declared at @p uri:@p line:@p col.
///
/// method_at_index_declaration() above reads MethodEntry, which only exists for
/// class methods.  A free function in a package is described by
/// ValueEntry::signature instead, and without this the scoped call path -- which
/// deliberately looks a declaration up by location rather than by name -- had no
/// way to read it, so `pkg::f(` returned no signatures at all.
static std::optional<SubroutineInfo> subroutine_at_index_declaration(const SyntaxIndex& index,
                                                                     const std::string& shard_uri,
                                                                     const std::string& uri,
                                                                     int line, int col) {
    for (const auto& value : index.values) {
        if (value.kind != "function" && value.kind != "task")
            continue;
        if (value.signature.empty())
            continue;
        const std::string value_uri = index.source_uri(value.file_id);
        const std::string& actual = value_uri.empty() ? shard_uri : value_uri;
        // ValueEntry lines are 1-based; an LSP location is 0-based.
        if (actual != uri || value.line != line + 1 || value.col != col)
            continue;
        if (auto parsed = subroutine_from_index_signature(value.signature, value.name))
            return parsed;
    }
    return std::nullopt;
}

static std::optional<SubroutineInfo> find_method_outside_document(const CrossFileLayers& layers,
                                                                  const std::string& name,
                                                                  const std::string& uri, int line,
                                                                  int col) {
    if (layers.opened) {
        for (const auto& shard : *layers.opened) {
            if (!shard.index)
                continue;
            if (auto found = method_at_index_declaration(*shard.index, shard.uri, name, uri, line, col))
                return found;
        }
    }
    if (const auto& project = layers.project) {
        // The declaring file's own shard holds it in the ordinary case; a
        // header's declarations live in the header's shard, which another
        // shard's file table still points at.
        for (const auto& shard : project->shards) {
            if (!shard.index || shard.uri != uri)
                continue;
            if (auto found = method_at_index_declaration(*shard.index, shard.uri, name, uri, line, col))
                return found;
        }
        for (const auto& shard : project->shards) {
            if (!shard.index || shard.uri == uri)
                continue;
            if (auto found = method_at_index_declaration(*shard.index, shard.uri, name, uri, line, col))
                return found;
        }
    }
    return std::nullopt;
}

/// Same location-keyed lookup as find_method_outside_document(), for a
/// package/module subroutine rather than a class method.  The declaring shard is
/// tried first so only one shard is scanned in the ordinary case.
static std::optional<SubroutineInfo> find_subroutine_at_declaration_outside_document(
    const CrossFileLayers& layers, const std::string& uri, int line, int col) {
    if (layers.opened) {
        for (const auto& shard : *layers.opened) {
            if (!shard.index)
                continue;
            if (auto found =
                    subroutine_at_index_declaration(*shard.index, shard.uri, uri, line, col))
                return found;
        }
    }
    if (const auto& project = layers.project) {
        for (const auto& shard : project->shards) {
            if (!shard.index || shard.uri != uri)
                continue;
            if (auto found =
                    subroutine_at_index_declaration(*shard.index, shard.uri, uri, line, col))
                return found;
        }
        for (const auto& shard : project->shards) {
            if (!shard.index || shard.uri == uri)
                continue;
            if (auto found =
                    subroutine_at_index_declaration(*shard.index, shard.uri, uri, line, col))
                return found;
        }
    }
    return std::nullopt;
}

static std::string format_arg(const ParamInfo& param) {
    std::vector<std::string> parts;
    if (!param.direction.empty())
        parts.push_back(param.direction);
    if (!param.type.empty() && param.type != "void")
        parts.push_back(param.type);
    parts.push_back(param.name);
    if (!param.default_value.empty())
        parts.push_back("= " + param.default_value);

    std::string out;
    for (const auto& part : parts) {
        if (!out.empty())
            out += ' ';
        out += part;
    }
    return out;
}

static int resolve_active(const std::variant<int, std::string>& active,
                          const std::vector<ParamInfo>& params) {
    if (std::holds_alternative<int>(active))
        return std::get<int>(active);
    const auto& name = std::get<std::string>(active);
    for (size_t i = 0; i < params.size(); ++i) {
        if (params[i].name == name)
            return (int)i;
    }
    return 0;
}

static lsSignatureHelp make_help(const std::string& label, const std::vector<std::string>& parts,
                                 int active) {
    lsSignatureInformation sig;
    sig.label = label;
    for (const auto& part : parts) {
        lsParameterInformation p;
        p.label = part;
        sig.parameters.push_back(std::move(p));
    }

    lsSignatureHelp help;
    help.signatures.push_back(std::move(sig));
    help.activeSignature = 0;
    help.activeParameter = active;
    return help;
}

} // namespace

std::optional<lsSignatureHelp> provide_signature_help(const Analyzer& analyzer,
                                                      const lsTextDocumentPositionParams& params) {
    // Signature help fires on '(' and ',' -- from the same notification that
    // started the reparse -- so `get_state()` is a text-only placeholder
    // exactly when the user is typing the argument list this exists to
    // describe.  See Analyzer::symbol_at().
    auto state = analyzer.get_parsed_state(params.textDocument.uri.raw_uri_);
    if (!state || !state->tree)
        return std::nullopt;

    // position.character counts UTF-16 code units, so it is a byte offset only
    // on an all-ASCII line; see lsp_position_to_byte_offset().
    if (params.position.line > std::count(state->text.begin(), state->text.end(), '\n'))
        return std::nullopt;
    const size_t cursor = std::min(lsp_position_to_byte_offset(state->text, params.position.line,
                                                               params.position.character),
                                   state->text.size());
    const std::string prefix = blank_strings_and_comments(state->text.substr(0, cursor));

    auto ctx = find_call_context(prefix);
    if (!ctx)
        return std::nullopt;

    // Once, here, rather than inside each helper below; see CrossFileLayers.
    const auto layers = CrossFileLayers::gather(analyzer, params.textDocument.uri.raw_uri_);

    if (ctx->is_module_param) {
        auto params_info =
            find_module_params(layers, *state->tree, state->normalized_path, ctx->name);
        if (!params_info)
            return std::nullopt;
        std::vector<std::string> labels;
        for (const auto& param : *params_info)
            labels.push_back(format_arg(param));
        int active = std::min(resolve_active(ctx->active, *params_info),
                              std::max((int)params_info->size() - 1, 0));
        return make_help(
            "module " + ctx->name + " #(" +
                [&] {
                    std::string joined;
                    for (size_t i = 0; i < labels.size(); ++i) {
                        if (i)
                            joined += ", ";
                        joined += labels[i];
                    }
                    return joined;
                }() +
                ")",
            labels, active);
    }

    std::optional<SubroutineInfo> subroutine;
    if (ctx->is_scoped || ctx->is_member_call || ctx->is_constructor()) {
        // `my_item::type_id::create(...)` names one declaration, and the class
        // the call is written on usually has a same-named method of its own --
        // UVM's factory macros give every class a `create`, and every class has
        // a `new`.  Ask which one is meant instead of matching the bare name;
        // when that is not known, nothing is the honest answer.
        //
        // The callee may be lines above the cursor: argument lists wrap.
        const size_t line_start = prefix.rfind('\n', ctx->name_offset) + 1;
        const int callee_line = params.position.line -
                                (int)std::count(prefix.begin() + (std::ptrdiff_t)line_start,
                                                prefix.end(), '\n');
        const auto callee = analyzer.callees(
            state, {{callee_line, lsp_column_from_byte_offset(state->text, line_start,
                                                              ctx->name_offset)}});
        if (const auto* def = callee[0].formals ? &callee[0].location : nullptr) {
            if (def->uri == params.textDocument.uri.raw_uri_) {
                subroutine = subroutine_at_declaration(*state->tree, ctx->name, def->line, def->col);
            } else {
                // The class often lives in another file.  An open buffer has a
                // tree to read the parameter list from; a closed project file
                // is described by its shard, whose MethodEntry carries the
                // formals as written.
                if (auto other = analyzer.get_state(def->uri); other && other->tree)
                    subroutine = subroutine_at_declaration(*other->tree, ctx->name, def->line, def->col);
                // Or a class of this file has it from a header's macro.
                if (!subroutine)
                    subroutine = subroutine_at_declaration(*state->tree, ctx->name, def->line,
                                                           def->col, def->uri);
                if (!subroutine)
                    subroutine =
                        find_method_outside_document(layers, ctx->name, def->uri, def->line,
                                                     def->col);
                // `pkg::f(...)` where the package lives in a closed file: not a
                // class method, so MethodEntry has nothing, but the shard's
                // ValueEntry carries the formals.
                if (!subroutine)
                    subroutine = find_subroutine_at_declaration_outside_document(
                        layers, def->uri, def->line, def->col);
            }
        }
        if (!subroutine)
            return std::nullopt;
    } else {
        subroutine = subroutine_from_tree(*state->tree, ctx->name);
        // A call to a function imported from a package is normally a call into
        // another file, so the current document's AST is only the first place
        // to look.  Hover and go-to-definition already resolve these; signature
        // help asking the same shards keeps the three consistent.
        if (!subroutine)
            subroutine = find_subroutine_outside_document(layers, ctx->name);
    }

    if (!subroutine) {
        auto params_info =
            find_module_params(layers, *state->tree, state->normalized_path, ctx->name);
        if (!params_info)
            return std::nullopt;
        std::vector<std::string> labels;
        for (const auto& param : *params_info)
            labels.push_back(format_arg(param));
        int active = std::min(resolve_active(ctx->active, *params_info),
                              std::max((int)params_info->size() - 1, 0));
        std::string joined;
        for (size_t i = 0; i < labels.size(); ++i) {
            if (i)
                joined += ", ";
            joined += labels[i];
        }
        return make_help("module " + ctx->name + " #(" + joined + ")", labels, active);
    }

    std::vector<std::string> labels;
    for (const auto& arg : subroutine->args)
        labels.push_back(format_arg(arg));

    std::string prefix_label;
    if (subroutine->kind == "function" && !subroutine->return_type.empty() &&
        subroutine->return_type != "void")
        prefix_label = "function " + subroutine->return_type + " ";
    else if (subroutine->kind == "task")
        prefix_label = "task ";

    std::string joined;
    for (size_t i = 0; i < labels.size(); ++i) {
        if (i)
            joined += ", ";
        joined += labels[i];
    }
    int active = std::min(resolve_active(ctx->active, subroutine->args),
                          std::max((int)subroutine->args.size() - 1, 0));
    return make_help(prefix_label + ctx->name + "(" + joined + ")", labels, active);
}
