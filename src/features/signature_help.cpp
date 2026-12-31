#include "signature_help.hpp"
#include "../design_units.hpp"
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
    size_t name_offset{0}; ///< of the callee in the prefix
};

struct ParamInfo {
    std::string name;
    std::string direction;
    std::string type;
    std::string default_value;
};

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
        return ctx;
    }
    return std::nullopt;
}

static std::optional<std::vector<ParamInfo>> module_params_from_module(const ModuleEntry& module) {
    std::vector<ParamInfo> params;
    for (const auto& port : module.ports) {
        if (!port.is_parameter())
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

static std::optional<std::vector<ParamInfo>>
find_module_params(const Analyzer& analyzer, const std::shared_ptr<const DocumentState>& state,
                   const std::string& name) {
    DesignUnits units(analyzer, state);
    const auto* unit = units.find(name);
    return unit ? module_params_from_module(*unit->module) : std::nullopt;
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

template <typename Param>
int resolve_active(const std::variant<int, std::string>& active,
                   const std::vector<Param>& params) {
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

    if (ctx->is_module_param) {
        const auto params_info = find_module_params(analyzer, state, ctx->name);
        if (!params_info)
            return std::nullopt;
        std::vector<std::string> labels;
        std::string joined;
        for (const auto& param : *params_info) {
            labels.push_back(format_arg(param));
            joined += (joined.empty() ? "" : ", ") + labels.back();
        }
        return make_help("module " + ctx->name + " #(" + joined + ")", labels,
                         std::min(resolve_active(ctx->active, *params_info),
                                  std::max((int)params_info->size() - 1, 0)));
    }

    // Which declaration is meant is the resolver's answer: two packages can both have a
    // `crc`, every class has a `new`.  When it is not known, nothing is shown.
    //
    // The callee may be lines above the cursor: argument lists wrap.
    const size_t line_start = prefix.rfind('\n', ctx->name_offset) + 1;
    const int callee_line = params.position.line -
                            (int)std::count(prefix.begin() + (std::ptrdiff_t)line_start,
                                            prefix.end(), '\n');
    const auto signature = analyzer.signature_of_call(
        state, {callee_line,
                lsp_column_from_byte_offset(state->text, line_start, ctx->name_offset)});
    if (!signature)
        return std::nullopt;

    std::vector<std::string> labels;
    std::string joined;
    for (const auto& formal : signature->formals) {
        labels.push_back(formal.text);
        joined += (joined.empty() ? "" : ", ") + formal.text;
    }
    std::string before;
    if (signature->kind == "task")
        before = "task ";
    else if (!signature->return_type.empty() && signature->return_type != "void")
        before = "function " + signature->return_type + " ";
    return make_help(before + ctx->name + "(" + joined + ")", labels,
                     std::min(resolve_active(ctx->active, signature->formals),
                              std::max((int)labels.size() - 1, 0)));
}
