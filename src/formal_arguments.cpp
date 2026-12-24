#include "formal_arguments.hpp"

#include "string_utils.hpp"

namespace {

std::string_view trimmed(std::string_view text) {
    const size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos)
        return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

/// @p text with comments turned into a space and strings emptied, so that no
/// comma or bracket in them counts.  Nothing when one is not closed.
std::optional<std::string> code_only(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '"') {
            for (++i; i < text.size() && text[i] != '"'; ++i)
                if (text[i] == '\\')
                    ++i;
            if (i >= text.size())
                return std::nullopt;
            out += "\"\"";
        } else if (text.substr(i, 2) == "//") {
            i = text.find('\n', i);
            if (i == std::string_view::npos)
                break;
            out += ' ';
        } else if (text.substr(i, 2) == "/*") {
            i = text.find("*/", i + 2);
            if (i == std::string_view::npos)
                return std::nullopt;
            ++i;
            out += ' ';
        } else {
            out += text[i];
        }
    }
    return out;
}

/// `ref bit [7:0] data[$] = '{}`: its name is the last identifier before the
/// default and the unpacked dimensions.
std::optional<FormalArgument> formal_argument(std::string_view text, size_t equals) {
    FormalArgument formal;
    formal.has_default = equals != std::string_view::npos;
    text = trimmed(text.substr(0, equals));
    while (!text.empty() && text.back() == ']') {
        int depth = 0;
        size_t open = text.size();
        while (open > 0) {
            --open;
            if (text[open] == ']')
                ++depth;
            else if (text[open] == '[' && --depth == 0)
                break;
        }
        if (depth != 0)
            return std::nullopt;
        text = trimmed(text.substr(0, open));
    }
    size_t start = text.size();
    while (start > 0 && is_identifier_char(text[start - 1]))
        --start;
    // An escaped identifier may be anything; its end alone is not its name.
    if (start == text.size() || text.find('\\') != std::string_view::npos)
        return std::nullopt;
    formal.name = std::string(text.substr(start));
    return formal;
}

} // namespace

std::optional<std::vector<FormalArgument>> formal_arguments(std::string_view ports) {
    std::vector<FormalArgument> formals;
    const auto code = code_only(ports);
    if (!code)
        return std::nullopt;
    auto text = trimmed(*code);
    if (text.empty())
        return formals;
    if (text.size() < 2 || text.front() != '(' || text.back() != ')')
        return std::nullopt;
    text = trimmed(text.substr(1, text.size() - 2));
    if (text.empty())
        return formals;

    int depth = 0;
    size_t start = 0;
    size_t equals = std::string_view::npos; // in the formal at `start`
    for (size_t i = 0; i <= text.size(); ++i) {
        const char c = i < text.size() ? text[i] : ',';
        if (c == '(' || c == '[' || c == '{') {
            ++depth;
        } else if (c == ')' || c == ']' || c == '}') {
            --depth;
        } else if (c == '=' && depth == 0 && equals == std::string_view::npos) {
            equals = i - start;
        } else if (c == ',' && depth == 0) {
            auto formal = formal_argument(text.substr(start, i - start), equals);
            if (!formal)
                return std::nullopt;
            formals.push_back(std::move(*formal));
            start = i + 1;
            equals = std::string_view::npos;
        }
    }
    if (depth != 0)
        return std::nullopt;
    return formals;
}

std::optional<std::vector<FormalArgument>>
formal_arguments_of_signature(std::string_view signature, std::string_view name) {
    // make_subroutine_signature() lists one formal per line, broken at every
    // comma: a `//` comment that holds one no longer ends where it did.
    if (signature.find("//") != std::string_view::npos)
        return std::nullopt;
    if (signature.starts_with("```"))
        signature.remove_prefix(3);
    if (signature.ends_with("```"))
        signature.remove_suffix(3);
    signature = trimmed(signature);
    const auto head = " " + std::string(name);
    if (signature.ends_with(head))
        return std::vector<FormalArgument>{};
    const size_t at = signature.find(head + "(");
    if (at == std::string_view::npos)
        return std::nullopt;
    return formal_arguments(signature.substr(at + head.size()));
}
