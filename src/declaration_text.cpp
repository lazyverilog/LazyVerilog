#include "declaration_text.hpp"

#include "analyzer.hpp"
#include "lsp_position.hpp"
#include "slang_source_manager.hpp"
#include "string_utils.hpp"
#include "syntax_index_shared.hpp"

#include <algorithm>

namespace {

/// @p text on one line, comments left out.
std::string on_one_line(std::string_view text) {
    using slang::parsing::TokenKind;
    SourceTextLexer lexer(text);
    std::string result;
    bool apart = false;
    for (auto token = lexer.lex(); token.kind != TokenKind::EndOfFile; token = lexer.lex()) {
        const auto raw = token.rawText();
        // What the source writes together is together: the lexer alone takes `8'h6e` apart.
        apart |= !token.trivia().empty() || token.kind == TokenKind::LineContinuation;
        if (token.kind == TokenKind::LineContinuation || raw.empty())
            continue;
        if (apart && !result.empty())
            result += ' ';
        apart = false;
        result += raw;
    }
    return result;
}

} // namespace

const DeclarationTexts::File& DeclarationTexts::file(std::string_view uri) {
    if (const auto known = files_.find(uri); known != files_.end())
        return known->second;
    File file;
    const auto open = std::ranges::find(
        open_, uri, [](const auto& each) { return uri_from_path(each->normalized_path); });
    if (open != open_.end())
        file.text = std::shared_ptr<const std::string>(*open, &(*open)->text);
    else if (auto text = read_file_text_optional(path_from_file_uri(std::string(uri))))
        file.text = std::make_shared<const std::string>(std::move(*text));
    if (file.text) {
        file.lines.push_back(0);
        for (auto at = file.text->find('\n'); at != std::string::npos;
             at = file.text->find('\n', at + 1))
            file.lines.push_back(at + 1);
    }
    return files_.emplace(uri, std::move(file)).first->second;
}

std::string DeclarationTexts::part(names::DeclRef ref, names::Text names::Decl::*which) {
    const auto& decl = project_.decl(ref);
    const auto& part = decl.*which;
    if (part.made())
        return std::string(project_.graph(ref.shard).text(part.at));
    if (part.size == 0)
        return {};
    const auto& [text, lines] = file(project_.uri(ref));
    if (!text || decl.line < 1 || size_t(decl.line) > lines.size())
        return {};
    const size_t line = lines[size_t(decl.line) - 1];
    const size_t at = line + lsp_position_to_byte_offset(std::string_view(*text).substr(line), 0,
                                                         decl.col);
    // The file may have changed since it was indexed: then the name is not there.
    auto name = std::string_view(*text).substr(std::min(at, text->size()));
    if (name.starts_with('\\'))
        name.remove_prefix(1);
    const auto from = int64_t(at) + part.from();
    if (!name.starts_with(project_.name(ref)) || from < 0 ||
        size_t(from) + part.size > text->size())
        return {};
    return on_one_line(std::string_view(*text).substr(size_t(from), part.size));
}

std::string DeclarationTexts::type(names::DeclRef decl) {
    auto result = head(decl);
    if (const auto behind = dimensions(decl); !behind.empty())
        result += (result.empty() ? "" : " ") + behind;
    return result;
}

std::vector<std::string> DeclarationTexts::formals(names::DeclRef subroutine) {
    std::vector<std::string> result;
    const auto formals = formals_of_(subroutine);
    if (!formals)
        return result;
    for (const auto formal : *formals) {
        auto text = head(formal);
        if (!text.empty())
            text += ' ';
        text += project_.name(formal);
        if (const auto behind = dimensions(formal); !behind.empty())
            text += behind;
        if (const auto given = value(formal); !given.empty())
            text += " = " + given;
        result.push_back(std::move(text));
    }
    return result;
}

std::optional<std::vector<names::DeclRef>> FormalsOf::operator()(names::DeclRef decl) {
    const auto inner = project_.decl(decl).inner;
    if (inner == names::kNone ||
        project_.scope({decl.shard, inner}).kind != names::ScopeKind::Subroutine)
        return std::nullopt;
    const auto [file, unread] = files_.try_emplace(decl.shard);
    if (unread) {
        const auto& decls = project_.graph(decl.shard).decls;
        for (uint32_t i = 0; i < decls.size(); ++i)
            if (decls[i].kind == names::DeclKind::Formal)
                file->second[decls[i].scope].push_back({decl.shard, i});
        for (auto& [scope, formals] : file->second)
            std::ranges::sort(formals, {},
                              [&](names::DeclRef ref) { return project_.decl(ref).place; });
    }
    const auto found = file->second.find(inner);
    return found == file->second.end() ? std::vector<names::DeclRef>{} : found->second;
}

std::string_view word_for(const names::Project& project, names::DeclRef ref) {
    using enum names::DeclKind;
    const auto& decl = project.decl(ref);
    switch (decl.word) {
    case names::Word::Function: return "function";
    case names::Word::Task: return "task";
    case names::Word::Localparam: return "localparam";
    case names::Word::Net: return "net";
    case names::Word::Program: return "program";
    case names::Word::None: break;
    }
    switch (decl.kind) {
    case Module: return "module";
    case Interface: return "interface";
    case Package: return "package";
    case Class: return "class";
    case Typedef:
    case ForwardTypedef: return "typedef";
    case Parameter:
    case TypeParameter: return "parameter";
    case Variable:
        return project.scope({ref.shard, decl.scope}).kind == names::ScopeKind::Struct ? "field"
                                                                                       : "variable";
    case Local: return "variable";
    case Port:
    case ModportPort: return "port";
    case Formal: return "argument";
    case Genvar: return "genvar";
    case ClockVar: return "clockvar";
    case EnumMember: return "enum_member";
    default: return "symbol";
    }
}
