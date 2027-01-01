#include "port_type.hpp"

#include "slang_source_manager.hpp"
#include "syntax_index_shared.hpp"

#include <slang/syntax/AllSyntax.h>

#include <functional>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using slang::parsing::Token;
using slang::parsing::TokenKind;
using namespace slang::syntax;

namespace {

/// @p text with each name in it that @p replace answers for put as it says.  A name
/// behind `::` or `.` is of something else.
std::string
with_names_replaced(std::string_view text,
                    const std::function<std::optional<std::string>(std::string_view)>& replace) {
    std::string out;
    size_t copied = 0;
    auto before = TokenKind::Unknown;
    SourceTextLexer lexer(text);
    for (Token token = lexer.lex(); token.kind != TokenKind::EndOfFile; token = lexer.lex()) {
        if (token.kind == TokenKind::Identifier && before != TokenKind::DoubleColon &&
            before != TokenKind::Dot)
            if (const auto instead = replace(token.valueText())) {
                const size_t at = token.location().offset();
                out.append(text, copied, at - copied);
                out += *instead;
                copied = at + token.rawText().size();
            }
        before = token.kind;
    }
    return out.append(text, copied);
}

/// @p value as an operand: in parentheses unless it is one number or name.
std::string as_operand(const std::string& value) {
    SourceTextLexer lexer(value);
    for (Token token = lexer.lex(); token.kind != TokenKind::EndOfFile; token = lexer.lex())
        switch (token.kind) {
            case TokenKind::Identifier:
            case TokenKind::DoubleColon:
            case TokenKind::IntegerLiteral:
            case TokenKind::IntegerBase:
                break;
            default:
                return "(" + value + ")";
        }
    return value;
}

} // namespace

OutsideInstance::OutsideInstance(const ModuleEntry& module,
                                 const ParameterValueAssignmentSyntax* given,
                                 const slang::SourceManager& sm) {
    std::unordered_map<std::string_view, const ExpressionSyntax*> by_name;
    std::vector<const ExpressionSyntax*> by_place;
    if (given)
        for (const auto* each : given->parameters) {
            if (const auto* named = each->as_if<NamedParamAssignmentSyntax>())
                by_name.emplace(named->name.valueText(), named->expr);
            else if (const auto* ordered = each->as_if<OrderedParamAssignmentSyntax>())
                by_place.push_back(ordered->expr);
        }

    size_t place = 0;
    for (const auto& parameter : module.ports) {
        if (!parameter.is_parameter())
            continue;
        const ExpressionSyntax* value = nullptr;
        if (parameter.direction == "parameter") {
            if (const auto it = by_name.find(parameter.name); it != by_name.end())
                value = it->second;
            else if (place < by_place.size())
                value = by_place[place];
            ++place;
        }
        const auto written =
            value ? render_declaration_value_text(sm, *value, value->getFirstToken())
                  : std::string{};
        // A default can use the parameters before it.
        if (parameter.type == "type") {
            const auto* type = value ? value->as_if<DataTypeSyntax>() : nullptr;
            auto& result = types_[parameter.name] = type    ? render_type(sm, *type)
                                                    : value ? TypeText{written, {}}
                                                            : said(parameter.signal_type);
            if (result.empty())
                result.name = "logic";
        } else if (value) {
            values_[parameter.name] = as_operand(written);
        } else if (!parameter.default_value.empty()) {
            values_[parameter.name] = as_operand(said({{}, parameter.default_value}).packed);
        }
    }
}

TypeText OutsideInstance::said(const TypeText& inside) const {
    std::string inner; // dimensions of the type itself: behind those of the port
    const auto replace = [&](std::string_view name) -> std::optional<std::string> {
        if (const auto it = values_.find(name); it != values_.end())
            return it->second;
        if (const auto it = types_.find(name); it != types_.end()) {
            inner += it->second.packed;
            return it->second.name.empty() ? "logic" : it->second.name;
        }
        return std::nullopt;
    };
    TypeText result;
    result.name = with_names_replaced(inside.name, replace);
    const auto dimensions = std::exchange(inner, {});
    result.packed = with_names_replaced(inside.packed, replace) + dimensions;
    return result;
}
