#include "rename.hpp"
#include "../string_utils.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <fstream>
#include <slang/parsing/LexerFacts.h>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

/// How long an offer to rename waits for the project to be read.
constexpr std::chrono::milliseconds kOfferWait{300};

void require_everything_read(const Analyzer& analyzer) {
    if (!analyzer.wait_until_read())
        throw RenameRefused(Analyzer::kStillReading);
}

std::optional<PrepareRenameResult> prepare_rename(const Analyzer& analyzer,
                                                  const lsTextDocumentPositionParams& params,
                                                  bool implicit_project) {
    // While the project is read, the rename itself waits and tells: waiting here
    // would hold up every other request before a name is typed.
    const bool read = analyzer.wait_until_read(kOfferWait);
    auto ident = analyzer.identifier_at(params.textDocument.uri.raw_uri_, params.position.line,
                                        params.position.character);
    if (!ident || ident->name.empty()) {
        if (!read)
            throw RenameRefused(Analyzer::kStillReading);
        return std::nullopt;
    }
    if (read) {
        // The rename itself, so that what is offered here is not refused there --
        // but for files that are not indexed, which only the rename looks for.
        TextDocumentRename::Params rename;
        rename.textDocument.uri = params.textDocument.uri;
        rename.position = params.position;
        rename.newName = ident->name;
        provide_rename(analyzer, rename, implicit_project);
    }

    PrepareRenameResult result;
    result.range.start = lsPosition(ident->line, ident->col);
    result.range.end = lsPosition(ident->line, ident->end_col);
    result.placeholder = ident->name;
    return result;
}

namespace {

/// Whether @p name can be declared: letters, digits, `_` and `$`, and no keyword,
/// or `\\` and anything printable.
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

/// Text of the file a rename edit lands in: the open buffer's snapshot when the
/// file is open, otherwise the file on disk.  Read once per file per request.
const std::string* file_text(const Analyzer& analyzer, const std::string& uri,
                             std::unordered_map<std::string, std::string>& cache) {
    auto it = cache.find(uri);
    if (it != cache.end())
        return &it->second;

    if (auto state = analyzer.get_state(uri))
        return &cache.emplace(uri, state->text).first->second;

    std::ifstream in(path_from_file_uri(uri), std::ios::binary);
    if (!in)
        return nullptr;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return &cache.emplace(uri, buffer.str()).first->second;
}

/// The source that an edit's range currently covers, or nullopt when the range
/// does not exist in the file.
std::optional<std::string_view> text_in_range(std::string_view text, const lsRange& range) {
    if (range.start.line != range.end.line || range.end.character < range.start.character)
        return std::nullopt;

    size_t pos = 0;
    for (int i = 0; i < range.start.line; ++i) {
        pos = text.find('\n', pos);
        if (pos == std::string_view::npos)
            return std::nullopt;
        ++pos;
    }
    size_t end = text.find('\n', pos);
    if (end == std::string_view::npos)
        end = text.size();
    if (end > pos && text[end - 1] == '\r')
        --end;

    const auto line = text.substr(pos, end - pos);
    // range.*.character are UTF-16 columns; slicing the line needs bytes.  On an
    // ASCII line the two coincide, which is why treating them as byte indices
    // went unnoticed until a line carried non-ASCII text -- there the range
    // reached past the end of the line and the whole rename was refused.
    const size_t start_byte = lsp_col_to_byte_offset(line, 0, range.start.character);
    const size_t end_byte = lsp_col_to_byte_offset(line, 0, range.end.character);
    if (start_byte > line.size() || end_byte > line.size() || end_byte < start_byte)
        return std::nullopt;
    return line.substr(start_byte, end_byte - start_byte);
}

/// How many files of the project the file at @p uri is in declare a module @p name.
size_t declarations_in_project(const Analyzer& analyzer, const std::string& uri,
                               const std::string& name) {
    const auto index = analyzer.project_index_snapshot();
    const auto found = index->module_duplicates.find(name);
    if (found == index->module_duplicates.end())
        return index->module_by_name.count(name);
    const auto inputs = analyzer.parse_inputs();
    const auto project = inputs->project_root_for(path_from_file_uri(uri));
    return static_cast<size_t>(std::ranges::count_if(found->second, [&](const auto& ref) {
        return inputs->project_root_for(index->module_path(ref)) == project;
    }));
}

} // namespace

lsWorkspaceEdit provide_rename(const Analyzer& analyzer, const TextDocumentRename::Params& params,
                               bool implicit_project, const Analyzer::NotIndexed* not_indexed) {
    lsWorkspaceEdit workspace_edit;
    require_everything_read(analyzer);
    auto ident = analyzer.identifier_at(params.textDocument.uri.raw_uri_, params.position.line,
                                        params.position.character);
    if (!ident || ident->name.empty())
        return workspace_edit;
    // shortcut: keyed on the name alone, so a signal spelled like a duplicated
    // module is refused too; resolve the declaration kind if users hit it.
    if (implicit_project) {
        const auto count =
            declarations_in_project(analyzer, params.textDocument.uri.raw_uri_, ident->name);
        if (count > 1)
            throw RenameRefused(
                "`" + ident->name + "` is declared " + std::to_string(count) +
                " times in the implicit project; add a lazyverilog.toml to scope rename");
    }

    std::string new_name = params.newName;
    const bool escaped = new_name.starts_with('\\');
    if (escaped && new_name.ends_with(' '))
        new_name.pop_back();
    if (!is_free_identifier(new_name))
        throw RenameRefused("`" + params.newName + "` is not an identifier");
    std::string refusal;
    auto refs = analyzer.rename_locations(params.textDocument.uri.raw_uri_, params.position.line,
                                          params.position.character,
                                          escaped ? new_name.substr(1) : new_name, refusal,
                                          not_indexed);
    if (!refusal.empty())
        throw RenameRefused(refusal);
    if (escaped)
        new_name += ' '; // which ends it
    std::map<std::string, std::vector<lsTextEdit>> changes;
    std::unordered_map<std::string, std::string> texts;
    const auto place = [](const std::string& uri, int line) {
        return path_from_file_uri(uri) + ":" + std::to_string(line + 1);
    };
    bool covers_cursor = false;
    for (const auto& ref : refs) {
        lsTextEdit edit;
        edit.range.start = lsPosition(ref.line, ref.col);
        edit.range.end = lsPosition(ref.end_line, ref.end_col);
        // `.p,` is one token standing for both a port name and a same-spelled
        // net.  Renaming either half makes the shorthand illegal, so the token
        // is rewritten as the explicit `port(net)` form with the half that did
        // not change keeping its old spelling.  Replacing it outright would
        // silently rebind the connection to a net that does not exist.
        switch (ref.form) {
        case RefForm::ImplicitPortName:
            edit.newText = new_name + "(" + ident->name + ")";
            break;
        case RefForm::ImplicitPortValue:
            edit.newText = ident->name + "(" + new_name + ")";
            break;
        case RefForm::Plain:
            edit.newText = new_name;
            break;
        }

        // An identifier a macro pastes together (`` `MK_REG(status) `` declaring
        // `status_reg`) has no span in the source that spells it: the occurrence
        // is anchored at the macro argument but sized for the expanded name, so
        // applying it would overwrite whatever follows.  A rename that cannot
        // rewrite every occurrence must not rewrite some of them either — that
        // leaves the declaration and its uses disagreeing — so refuse the whole
        // request.
        const auto* text = file_text(analyzer, ref.uri, texts);
        const auto covered = text ? text_in_range(*text, edit.range) : std::nullopt;
        if (!covered || *covered != ident->name)
            throw RenameRefused("`" + ident->name + "` is not written as such at " +
                                place(ref.uri, ref.line) + "; not renaming it");
        covers_cursor |= ref.uri == params.textDocument.uri.raw_uri_ && ref.line == ident->line &&
                         ref.col == ident->col;

        changes[ref.uri].push_back(std::move(edit));
    }
    if (refs.empty())
        throw RenameRefused("cannot find the declaration of `" + ident->name +
                            "`; not renaming it");
    if (!covers_cursor)
        throw RenameRefused("the declaration of `" + ident->name + "` at " +
                            place(refs.front().uri, refs.front().line) +
                            " does not lead back to the use at " +
                            place(params.textDocument.uri.raw_uri_, ident->line) +
                            "; not renaming it, because uses would be left behind");
    workspace_edit.changes = std::move(changes);
    return workspace_edit;
}
