#pragma once

#include "../slang_source_manager.hpp"
#include "formatter_token.hpp"
#include <algorithm>
#include <iostream>
#include <memory>
#include <mutex>
#include <regex>
#include <string_view>
#include <unordered_map>
#include <slang/diagnostics/Diagnostics.h>
#include <slang/parsing/Lexer.h>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxKind.h>
#include <slang/text/SourceManager.h>
#include <slang/util/BumpAllocator.h>

namespace svfmt {

using FormatMarkerRegex = std::shared_ptr<const std::regex>;

inline FormatMarkerRegex compile_format_marker_regex_uncached(const std::string& pattern) {
    if (pattern.empty()) return nullptr;
    try {
        return std::make_shared<const std::regex>(pattern, std::regex::ECMAScript | std::regex::icase);
    } catch (const std::regex_error&) {
        return nullptr; // malformed — callers fall back to literal search
    }
}

inline FormatMarkerRegex cached_format_marker_regex(const std::string& pattern) {
    // Regex construction is surprisingly expensive in libstdc++/libc++, and a
    // TokenCollector is constructed for every format request.  Cache both valid
    // compiled regexes and invalid/empty patterns (stored as nullptr) so repeated
    // calls with the common default patterns do not repeatedly recompile.
    //
    // One process-wide map under a mutex, held only for the lookup: the cached
    // regexes are immutable shared_ptr<const std::regex>, so matching runs
    // unlocked.  It was thread_local, which MinGW's emulated TLS breaks: a
    // thread's storage is freed before its thread_local destructors run, so
    // every exiting worker destroyed this map from freed memory (heap
    // corruption at server exit).
    static std::mutex mutex;
    static std::unordered_map<std::string, FormatMarkerRegex> cache;
    std::lock_guard<std::mutex> lock(mutex);

    auto it = cache.find(pattern);
    if (it != cache.end())
        return it->second;

    FormatMarkerRegex compiled = compile_format_marker_regex_uncached(pattern);
    cache.emplace(pattern, compiled);
    return compiled;
}

// Use pre-compiled regex (cached by pattern across TokenCollector instances).
inline bool is_format_marker(std::string_view comment,
                              const FormatMarkerRegex& compiled_re,
                              const std::string& pattern_fallback) {
    if (compiled_re) {
        try {
            return std::regex_search(comment.begin(), comment.end(), *compiled_re);
        } catch (const std::exception& e) {
            // A malformed pattern is normally rejected and cached by
            // compile_format_marker_regex_uncached(), so reaching this point is
            // unexpected.  Do not silently change formatter control behavior:
            // emit a small stderr breadcrumb and fall through to the historical
            // literal-substring fallback below.  Non-std exceptions are not
            // caught here; letting them propagate is safer than hiding a
            // formatter/runtime invariant violation.
            std::cerr << "[lazyverilog] formatter marker regex failed: " << e.what() << "\n";
        }
    }
    if (pattern_fallback.empty()) return false;
    return comment.find(pattern_fallback) != std::string_view::npos;
}

class TokenCollector {
public:
    TokenCollector(const std::string& source, const FormatOptions& opts)
        : source_(source), opts_(opts),
          format_off_re_(cached_format_marker_regex(opts.format_off_comment_pattern)),
          format_on_re_(cached_format_marker_regex(opts.format_on_comment_pattern)) {}

    TokenStream collect() {
        SourceTextLexer lexer(source_);

        while (true) {
            slang::parsing::Token token = lexer.lex();
            if (token.kind == slang::parsing::TokenKind::EndOfFile) {
                // Slang can attach trivia that appears after the final real
                // token to the EOF token.  This matters for common end labels:
                //
                //   endmodule  // my_module
                //
                // If we break immediately on EOF, that trailing comment is
                // never promoted into the formatter token stream and safe mode
                // correctly reports a non-whitespace deletion.  EOF itself is
                // not rendered, but its trivia must be collected first.
                size_t token_pos = token.location().valid() ? token.location().offset()
                                                            : source_.size();
                token_pos = std::min(token_pos, source_.size());
                size_t trivia_total = 0;
                for (const auto& trivia : token.trivia())
                    trivia_total += trivia.getRawText().size();
                size_t trivia_pos = token_pos >= trivia_total ? token_pos - trivia_total : cursor_;
                for (const auto& trivia : token.trivia()) {
                    collect_trivia(trivia, trivia_pos);
                    trivia_pos += trivia.getRawText().size();
                }
                consume_gap_to(source_.size());
                break;
            }

            // Skip tokens that are inside a multiline define block already
            // consumed as a single passthrough token.
            if (token.location().valid() &&
                token.location().offset() < passthrough_end_)
                continue;

            // Slang comments and preprocessor directives can arrive as leading
            // trivia.  Promote comments to ordinary formatter tokens so every
            // pass sees one immutable linear token stream.
            //
            // Important: trivia does not always carry an explicit location, but
            // it is stored immediately before the parent token in source order.
            // Derive each trivia offset from the parent token offset instead of
            // searching for the raw text.  Searching is ambiguous for repeated
            // comments and, worse, can make cursor accounting drift so rendered
            // output drops or duplicates non-whitespace text.
            size_t token_pos = token.location().valid() ? token.location().offset()
                                                        : find_from_cursor(token.rawText());
            size_t trivia_total = 0;
            for (const auto& trivia : token.trivia())
                trivia_total += trivia.getRawText().size();
            size_t trivia_pos = token_pos >= trivia_total ? token_pos - trivia_total : cursor_;
            for (const auto& trivia : token.trivia()) {
                collect_trivia(trivia, trivia_pos);
                trivia_pos += trivia.getRawText().size();
            }

            // A format-off marker can be leading trivia on the current slang
            // token.  In that case collect_trivia() may have just consumed a
            // whole disabled region, including this token, as one immutable raw
            // passthrough body.  Re-check the token offset after trivia
            // promotion so we do not append the same token a second time.
            if (token.location().valid() &&
                token.location().offset() < passthrough_end_)
                continue;

            if (disabled_) {
                add_raw_until_token(token);
            } else if (!add_table_row(token)) {
                add_slang_token(token);
            }
        }
        mark_attribute_instances();
        mark_vector_literal_digits();
        mark_block_event_keywords();
        mark_production_join_keywords();
        freeze_whitespace_sensitive_arguments();
        mark_source_line_ends();
        mark_macro_roles();
        return tokens_;
    }

private:
    // LexemeFacts::macro_role: what `[format.macros]` says each macro
    // invocation is, looked up once here so every pass -- SyntaxPass first --
    // reads one fact.
    void mark_macro_roles() {
        const MacroClassifier mc(opts_.macros);
        for (Tok& t : tokens_)
            if (t.lex.kind == slang::parsing::TokenKind::MacroUsage && !t.lex.is_directive &&
                !t.lex.is_whitespace_sensitive && t.lex.comment_kind == CommentLexemeKind::None)
                t.lex.macro_role = mc.role(t.lex.text);
    }

    // slang's NumberParser takes the first vector-digit token after a base
    // marker whatever trivia precedes it, then keeps taking vector-digit
    // tokens only while each touches the previous one
    // (SyntaxFacts::isPossibleVectorDigit plus `trivia().empty()`).  Mirror
    // that rule exactly: anything looser glues a following identifier onto a
    // literal, anything tighter lets spacing turn a `?` digit into `? :`.
    void mark_vector_literal_digits() {
        using TKind = slang::parsing::TokenKind;
        auto is_vector_digit = [](TKind k) {
            return k == TKind::IntegerLiteral || k == TKind::Question ||
                   k == TKind::RealLiteral || k == TKind::Identifier;
        };
        for (size_t i = 0; i + 1 < tokens_.size(); ++i) {
            if (tokens_[i].lex.kind != TKind::IntegerBase)
                continue;
            size_t j = i + 1;
            if (!is_vector_digit(tokens_[j].lex.kind))
                continue;
            tokens_[j].lex.continues_vector_literal = true;
            while (j + 1 < tokens_.size() && is_vector_digit(tokens_[j + 1].lex.kind) &&
                   tokens_[j].lex.range.end().offset() == tokens_[j + 1].lex.range.start().offset()) {
                ++j;
                tokens_[j].lex.continues_vector_literal = true;
            }
            i = j;
        }
    }

    // `covergroup cg @@(begin f or end g);` -- inside a block event the
    // words `begin` and `end` say when a named block is entered or left.
    // They open and close nothing, so they are lexed as the plain words they
    // are here; left as keywords, the unmatched `begin` indented the rest of
    // the file.
    void mark_block_event_keywords() {
        using TKind = slang::parsing::TokenKind;
        auto next_code_token = [&](size_t i) {
            while (i < tokens_.size() &&
                   (tokens_[i].lex.is_whitespace_sensitive || tokens_[i].lex.is_directive ||
                    tokens_[i].lex.comment_kind != CommentLexemeKind::None))
                ++i;
            return i;
        };
        for (size_t i = 0; i < tokens_.size(); ++i) {
            if (tokens_[i].lex.kind != TKind::DoubleAt || tokens_[i].lex.is_whitespace_sensitive)
                continue;
            size_t j = next_code_token(i + 1);
            if (j >= tokens_.size() || tokens_[j].lex.kind != TKind::OpenParenthesis)
                continue;
            int depth = 0;
            for (; j < tokens_.size(); j = next_code_token(j + 1)) {
                const TKind k = tokens_[j].lex.kind;
                if (k == TKind::OpenParenthesis)
                    ++depth;
                else if (k == TKind::CloseParenthesis && --depth == 0)
                    break;
                else if (k == TKind::Semicolon)
                    break;
                else if (k == TKind::BeginKeyword || k == TKind::EndKeyword)
                    tokens_[j].lex.kind = TKind::Identifier;
            }
            i = j;
        }
    }

    // `` `DV_CHECK_FATAL(a   ==   b ,  "msg" ) `` -- a macro a project lists
    // under `[format.macros] whitespace_sensitive` (no macro is listed by
    // default; OpenTitan lists this one) may stringify or paste what it is
    // given, so the text between its parentheses is part of what the source
    // says.  Freeze it here as one verbatim token, the way a multi-line
    // `` `define `` and a format-off region are: a pass can only reproduce a
    // gap by reading the input's whitespace, which no pass may do.  The
    // parentheses stay tokens, so everything that asks where the invocation
    // ends still finds its `)`.
    void freeze_whitespace_sensitive_arguments() {
        using TKind = slang::parsing::TokenKind;
        if (opts_.macros.whitespace_sensitive.empty())
            return;
        auto listed = [&](std::string_view text) {
            if (!text.empty() && text.front() == '`')
                text.remove_prefix(1);
            // The list takes names with or without the backtick.
            for (const std::string& entry : opts_.macros.whitespace_sensitive) {
                std::string_view name = entry;
                if (!name.empty() && name.front() == '`')
                    name.remove_prefix(1);
                if (text == name)
                    return true;
            }
            return false;
        };
        auto offset = [](const Tok& t) { return t.lex.range.start().offset(); };
        for (size_t i = 0; i + 2 < tokens_.size(); ++i) {
            if (tokens_[i].lex.kind != TKind::MacroUsage || !listed(tokens_[i].lex.text))
                continue;
            const size_t open = i + 1;
            if (tokens_[open].lex.kind != TKind::OpenParenthesis || tokens_[open].lex.is_whitespace_sensitive)
                continue;
            // Anything that already owns its own text -- a directive, a
            // format marker, a frozen region -- is left to its owner.
            size_t close = open;
            int depth = 0;
            bool plain = true;
            for (size_t j = open; j < tokens_.size(); ++j) {
                const auto& lex = tokens_[j].lex;
                if (lex.is_directive || lex.is_whitespace_sensitive || lex.is_format_off_marker ||
                    lex.is_format_on_marker || lex.is_disabled_region_body) {
                    plain = false;
                    break;
                }
                if (lex.comment_kind != CommentLexemeKind::None)
                    continue;
                if (lex.kind == TKind::OpenParenthesis)
                    ++depth;
                else if (lex.kind == TKind::CloseParenthesis && --depth == 0) {
                    close = j;
                    break;
                }
            }
            if (!plain || close <= open + 1)
                continue;
            const size_t begin = offset(tokens_[open]) + tokens_[open].lex.text.size();
            const size_t end = offset(tokens_[close]);
            if (end <= begin || end > source_.size())
                continue;
            Tok frozen;
            frozen.lex.kind = TKind::Unknown;
            frozen.lex.text.assign(source_, begin, end - begin);
            frozen.lex.range = slang::SourceRange(
                slang::SourceLocation(slang::BufferID::getPlaceholder(), begin),
                slang::SourceLocation(slang::BufferID::getPlaceholder(), end));
            frozen.lex.is_whitespace_sensitive = true;
            frozen.immutable.input_trivia.original_column =
                tokens_[open].immutable.input_trivia.original_column + text_columns(tokens_[open].lex.text);
            // The gap before `)` is inside the frozen text now.
            auto& close_trivia = tokens_[close].immutable.input_trivia;
            close_trivia.original_newlines_before = 0;
            close_trivia.starts_original_line = false;
            tokens_.erase(tokens_.begin() + static_cast<std::ptrdiff_t>(open + 1),
                          tokens_.begin() + static_cast<std::ptrdiff_t>(close));
            tokens_.insert(tokens_.begin() + static_cast<std::ptrdiff_t>(open + 1), std::move(frozen));
            i = open + 1;
        }
    }

    // `main: rand join first second;` -- in a randsequence production
    // `rand join` interleaves the productions after it.  No `fork` is open, so
    // this `join` closes nothing and is lexed as the plain word it is here;
    // left as a keyword it closed the enclosing block and every later line
    // lost an indent level.  `rand` is followed by `join` nowhere else.
    //
    // `bins rest = default sequence;` -- the same for the catch-all transition
    // bin: this `sequence` declares nothing and no `endsequence` follows, so
    // left as a keyword it opened a block the rest of the file sat in.
    // `default` is followed by `sequence` nowhere else.
    void mark_production_join_keywords() {
        using TKind = slang::parsing::TokenKind;
        size_t prev = tokens_.size();
        for (size_t i = 0; i < tokens_.size(); ++i) {
            if (tokens_[i].lex.is_whitespace_sensitive || tokens_[i].lex.is_directive ||
                tokens_[i].lex.comment_kind != CommentLexemeKind::None)
                continue;
            if (tokens_[i].lex.kind == TKind::JoinKeyword && prev < tokens_.size() &&
                tokens_[prev].lex.kind == TKind::RandKeyword)
                tokens_[i].lex.kind = TKind::Identifier;
            if (tokens_[i].lex.kind == TKind::SequenceKeyword && prev < tokens_.size() &&
                tokens_[prev].lex.kind == TKind::DefaultKeyword)
                tokens_[i].lex.kind = TKind::Identifier;
            // `cell lib.b use other:config;` -- the suffix of a config's `use`
            // clause says the cell named is itself a configuration.  A
            // declaration's `config` never follows a colon.
            if (tokens_[i].lex.kind == TKind::ConfigKeyword && prev < tokens_.size() &&
                tokens_[prev].lex.kind == TKind::Colon)
                tokens_[i].lex.kind = TKind::Identifier;
            prev = i;
        }
    }

    // LexemeFacts::ends_source_line.  Backwards, so a run of comments after a
    // token is asked about once.
    void mark_source_line_ends() {
        for (size_t i = tokens_.size(); i-- > 0;) {
            if (i + 1 == tokens_.size()) {
                tokens_[i].lex.ends_source_line = true;
                continue;
            }
            const Tok& next = tokens_[i + 1];
            tokens_[i].lex.ends_source_line =
                next.immutable.input_trivia.starts_original_line ||
                next.lex.comment_kind == CommentLexemeKind::Line ||
                (next.lex.comment_kind == CommentLexemeKind::Block && next.lex.ends_source_line);
        }
    }

    // `(*` and `*)` are single lexemes in the LRM, so an attribute instance is
    // exactly an OpenParenthesis whose Star follows with no gap, closed by a
    // Star whose CloseParenthesis follows with no gap.  Comparing byte offsets
    // makes any intervening trivia -- a space, a comment -- break the pairing,
    // which is what separates `(* keep *)` from `(a * b)`.
    void mark_attribute_instances() {
        using TKind = slang::parsing::TokenKind;
        auto adjacent = [&](size_t a, size_t b) {
            return tokens_[a].lex.range.end().offset() == tokens_[b].lex.range.start().offset();
        };

        for (size_t i = 0; i + 1 < tokens_.size(); ++i) {
            if (tokens_[i].lex.kind != TKind::OpenParenthesis ||
                tokens_[i + 1].lex.kind != TKind::Star || !adjacent(i, i + 1))
                continue;

            for (size_t j = i + 2; j + 1 < tokens_.size(); ++j) {
                // An attribute instance cannot span a statement boundary; stop
                // rather than let an unterminated `(*` swallow the rest of the
                // file.
                if (tokens_[j].lex.kind == TKind::Semicolon)
                    break;
                if (tokens_[j].lex.kind != TKind::Star ||
                    tokens_[j + 1].lex.kind != TKind::CloseParenthesis || !adjacent(j, j + 1))
                    continue;
                for (size_t k = i; k <= j + 1; ++k)
                    tokens_[k].lex.in_attribute_instance = true;
                i = j + 1;
                break;
            }
        }
    }

    const std::string& source_;
    const FormatOptions& opts_;
    FormatMarkerRegex format_off_re_;
    FormatMarkerRegex format_on_re_;
    TokenStream tokens_;
    size_t cursor_{0};
    bool disabled_{false};
    bool in_table_{false};
    // in_table_row(): where its last scan stopped, and what it said.
    size_t table_scan_end_{0};
    bool table_scan_row_{false};
    bool just_entered_disabled_region_{false};
    size_t passthrough_end_{0}; // end of a frozen multiline define block
    int line_{0};
    int col_{0};
    int pending_newlines_{0};

    void consume_text(std::string_view text, bool trivia) {
        cursor_ += text.size();
        size_t start = 0;
        for (size_t nl; (nl = text.find('\n', start)) != std::string_view::npos; start = nl + 1) {
            ++line_;
            col_ = 0;
            if (trivia)
                ++pending_newlines_;
        }
        // Columns, not bytes, as the renderer counts them.
        col_ += text_columns(text.substr(start));
    }

    size_t find_from_cursor(std::string_view text) const {
        if (text.empty()) return cursor_;
        size_t found = source_.find(std::string(text), cursor_);
        return found == std::string::npos ? cursor_ : found;
    }

    void consume_gap_to(size_t pos) {
        if (pos <= cursor_) return;
        consume_text(std::string_view(source_).substr(cursor_, pos - cursor_), true);
    }

    // Whether the next token starts a source line.  A frozen multi-line
    // `` `define `` and a disabled region's body may hold the newline that
    // ends them, so the line break before what follows is in that token's
    // text and not in `pending_newlines_`.
    bool at_source_line_start() const {
        return pending_newlines_ > 0 || tokens_.empty() ||
               (!tokens_.back().lex.text.empty() && tokens_.back().lex.text.back() == '\n');
    }

    void add_token(slang::parsing::TokenKind kind, std::string_view text, size_t pos,
                   bool is_directive, bool whitespace_sensitive,
                   CommentLexemeKind comment_kind = CommentLexemeKind::None,
                   bool is_format_off_marker = false,
                   bool is_format_on_marker = false,
                   bool is_disabled_region_body = false,
                   slang::syntax::SyntaxKind directive_kind = slang::syntax::SyntaxKind::Unknown) {
        Tok tok;
        auto& lex = tok.lex;
        lex.kind = kind;
        lex.text.assign(text);
        lex.directive_kind = is_directive ? directive_kind : slang::syntax::SyntaxKind::Unknown;
        lex.range = slang::SourceRange(slang::SourceLocation(slang::BufferID::getPlaceholder(), pos),
                                        slang::SourceLocation(slang::BufferID::getPlaceholder(), pos + text.size()));
        lex.is_directive = is_directive;
        lex.is_whitespace_sensitive = whitespace_sensitive;
        // Escaped-identifier spelling is a lexical fact, decided here from the
        // token's own text rather than re-derived by a pass.  Gating on
        // Identifier keeps macro line-continuations, which also begin with a
        // backslash, out of it.
        lex.is_escaped_identifier =
            kind == slang::parsing::TokenKind::Identifier && !text.empty() && text.front() == '\\';
        lex.comment_kind = comment_kind;
        lex.is_format_off_marker = is_format_off_marker;
        lex.is_format_on_marker = is_format_on_marker;
        lex.is_disabled_region_body = is_disabled_region_body;
        tok.immutable.input_trivia.original_newlines_before = pending_newlines_;
        tok.immutable.input_trivia.starts_original_line = at_source_line_start();
        tok.immutable.input_trivia.original_column = col_;
        tokens_.push_back(std::move(tok));

        pending_newlines_ = 0;
    }

    void collect_trivia(const slang::parsing::Trivia& trivia, size_t pos) {
        using TK = slang::parsing::TokenKind;
        using TV = slang::parsing::TriviaKind;
        std::string_view raw = trivia.getRawText();
        if (raw.empty()) return;
        if (pos + raw.size() <= cursor_)
            return;
        if (pos < cursor_) {
            raw.remove_prefix(cursor_ - pos);
            pos = cursor_;
            if (raw.empty()) return;
        }

        if (disabled_) {
            size_t end = pos + raw.size();
            consume_disabled_region_boundary_newline(end);
            std::string_view raw_chunk(source_.data() + cursor_, end - cursor_);
            const bool is_comment = trivia.kind == TV::LineComment || trivia.kind == TV::BlockComment;
            const CommentLexemeKind comment_kind =
                trivia.kind == TV::LineComment ? CommentLexemeKind::Line :
                trivia.kind == TV::BlockComment ? CommentLexemeKind::Block :
                CommentLexemeKind::None;
            const bool format_on = is_comment && is_format_marker(raw, format_on_re_, opts_.format_on_comment_pattern);
            if (!raw_chunk.empty())
                add_token(TK::Unknown, raw_chunk, cursor_, false, true,
                          comment_kind, false, format_on);
            if (trivia.kind == TV::LineComment || trivia.kind == TV::BlockComment) {
                if (format_on)
                    disabled_ = false;
            }
            consume_text(raw_chunk, false);
            return;
        }

        consume_gap_to(pos);

        if (trivia.kind == TV::LineComment || trivia.kind == TV::BlockComment) {
            bool format_off = is_format_marker(raw, format_off_re_, opts_.format_off_comment_pattern);
            bool format_on = is_format_marker(raw, format_on_re_, opts_.format_on_comment_pattern);
            const CommentLexemeKind comment_kind =
                trivia.kind == TV::LineComment ? CommentLexemeKind::Line : CommentLexemeKind::Block;
            // A format-off marker keeps its original column, like the region
            // it opens: the frozen body carries the on-marker's leading
            // whitespace verbatim, so the off-marker carries its own.  Only
            // when it starts its line -- after code, the gap is ordinary
            // spacing.
            std::string_view marker = raw;
            size_t marker_pos = pos;
            const bool starts_line = at_source_line_start();
            if (format_off && starts_line) {
                size_t line_start = pos;
                while (line_start > 0 && (source_[line_start - 1] == ' ' || source_[line_start - 1] == '\t'))
                    --line_start;
                if (line_start == 0 || source_[line_start - 1] == '\n') {
                    marker = std::string_view(source_.data() + line_start, pos + raw.size() - line_start);
                    marker_pos = line_start;
                }
            }
            // `assign a = b; // verilog_format: off` -- a marker after code is
            // on a line that is still formatted, so it is an ordinary trailing
            // comment there: a passthrough token has no spacing and no line of
            // its own to keep, and was rendered at column 0 or glued to the
            // code.  The region it opens starts on the next line all the same.
            const bool trailing_off = format_off && !starts_line &&
                                      comment_kind == CommentLexemeKind::Line;
            // A format-on marker that closes a region is part of the region's
            // body (collect_disabled_region_body()), so one reaching here
            // closes nothing: it is an ordinary comment, indented like one.
            // As a passthrough it rendered at column 0.
            const bool verbatim = !trailing_off && format_off;
            // Blanks between a `//` comment's text and its line's end are not
            // part of the comment: the output has none there, so no width may
            // count them.  A verbatim marker keeps its bytes.
            if (comment_kind == CommentLexemeKind::Line && !verbatim)
                marker = marker.substr(0, marker.find_last_not_of(" \t") + 1);
            add_token(TK::Unknown, marker, marker_pos, false, verbatim, comment_kind,
                      format_off && !trailing_off, false);
            if (format_off) {
                disabled_ = true;
                just_entered_disabled_region_ = true;
                consume_text(raw, true);
                collect_disabled_region_body();
                return;
            }
            if (format_on) disabled_ = false;
            // The comment is its own token now, so its text is not leading
            // whitespace of the next one.  Counting the `\n` inside a block
            // comment there made `/* a\n b */ reg k;` report a line break
            // before `reg` that is not in the source; once formatting moved
            // `reg` down a line, the second pass saw two and added a blank.
            consume_text(raw, false);
            return;
        }
        // Whitespace trivia is not a token.  It only contributes immutable source
        // layout facts used by passes such as WrapPass and BlankLinePass.
        consume_text(raw, true);
    }

    // One past the `)` closing the formal list of the `` `define `` at
    // `start`, or npos when it has none.  The list follows the name with no
    // gap (IEEE 1800 22.5.1); a `;` before its `)` means it is not one.
    size_t define_formals_end(size_t start) const {
        const size_t n = source_.size();
        size_t p = start + std::string_view("`define").size();
        while (p < n && (source_[p] == ' ' || source_[p] == '\t'))
            ++p;
        if (p < n && source_[p] == '\\') {
            while (p < n && !std::isspace(static_cast<unsigned char>(source_[p])))
                ++p;
        } else {
            while (p < n && (std::isalnum(static_cast<unsigned char>(source_[p])) || source_[p] == '_' ||
                             source_[p] == '$'))
                ++p;
        }
        if (p >= n || source_[p] != '(')
            return std::string::npos;
        int depth = 0;
        for (; p < n; ++p) {
            const char c = source_[p];
            if (c == '"') {
                for (++p; p < n && source_[p] != '"' && source_[p] != '\n'; ++p)
                    if (source_[p] == '\\')
                        ++p;
            } else if (c == '/' && p + 1 < n && source_[p + 1] == '/') {
                p = source_.find('\n', p);
                if (p == std::string::npos)
                    return std::string::npos;
            } else if (c == '/' && p + 1 < n && source_[p + 1] == '*') {
                p = source_.find("*/", p + 2);
                if (p == std::string::npos)
                    return std::string::npos;
                ++p;
            } else if (c == ';') {
                return std::string::npos;
            } else if (c == '(') {
                ++depth;
            } else if (c == ')' && --depth == 0) {
                return p + 1;
            }
        }
        return std::string::npos;
    }

    // Returns the source offset one-past-the-end of a multiline `define block
    // that starts at 'start', or 0 if the define is a single-line define.
    size_t find_multiline_define_end(size_t start) const {
        size_t src_size = source_.size();
        // `define M(a,
        //           b) \
        // -- the formal list may span lines without a backslash, so the
        // body starts on the line of its `)`.  Only checking the first line
        // left such a macro unfrozen, and its body was formatted as code.
        const size_t formals_end = define_formals_end(start);
        const bool formals_span_lines =
            formals_end != std::string::npos &&
            source_.find('\n', start) < formals_end;
        const size_t body_line = formals_span_lines ? formals_end : start;
        // Find end of first line and check for backslash continuation.
        size_t eol = source_.find('\n', body_line);
        if (eol == std::string::npos) return formals_span_lines ? src_size : 0;
        // On a CRLF line the `\r` belongs to the terminator, not to the text
        // before it, so `\` `\r` `\n` is a continuation too.
        auto is_trailing_blank = [](char c) { return c == ' ' || c == '\t' || c == '\r'; };
        size_t check = eol;
        while (check > body_line && is_trailing_blank(source_[check - 1]))
            --check;
        if (check == body_line || source_[check - 1] != '\\')
            return formals_span_lines ? eol + 1 : 0;

        // Walk continuation lines.
        size_t pos = eol + 1;
        while (pos < src_size) {
            size_t next_eol = source_.find('\n', pos);
            size_t line_end = (next_eol == std::string::npos) ? src_size : next_eol;
            size_t chk = line_end;
            while (chk > pos && is_trailing_blank(source_[chk - 1]))
                --chk;
            bool has_cont = (chk > pos && source_[chk - 1] == '\\');
            pos = (next_eol == std::string::npos) ? src_size : next_eol + 1;
            if (!has_cont) break;
        }
        return pos;
    }

    void add_slang_token(const slang::parsing::Token& token) {
        std::string_view raw = token.rawText();
        size_t pos = token.location().valid() ? token.location().offset() : find_from_cursor(raw);
        consume_gap_to(pos);

        // A merge conflict left in the file: `<<<<<<< HEAD`, `|||||||`,
        // `=======`, `>>>>>>> topic`.  slang lexes the markers as shift and
        // equality operators, and formatting them as code spread `<<<<<<<`
        // into `<<< <<< <`, which git no longer recognizes.  As clang-format
        // does, each marker line is one token and the sides are the branches
        // of an `` `ifdef ``, so each side is formatted on its own and the
        // markers stay at column 0.
        if (const auto marker = conflict_marker_kind(pos); marker != slang::syntax::SyntaxKind::Unknown) {
            size_t line_end = source_.find('\n', pos);
            if (line_end == std::string::npos)
                line_end = source_.size();
            std::string_view marker_raw(source_.data() + pos, line_end - pos);
            add_token(slang::parsing::TokenKind::Directive, marker_raw, pos, true, false,
                      CommentLexemeKind::None, false, false, false, marker);
            consume_text(marker_raw, false);
            passthrough_end_ = line_end;
            return;
        }

        slang::parsing::TokenKind kind = token.kind;
        bool directive = (kind == slang::parsing::TokenKind::Directive);

        // Freeze multiline `define blocks as a single passthrough token so
        // no formatting pass can rewrite internal spacing or newlines.
        if (directive && token.directiveKind() == slang::syntax::SyntaxKind::DefineDirective) {
            size_t define_end = find_multiline_define_end(pos);
            if (define_end > pos) {
                std::string_view define_raw(source_.data() + pos, define_end - pos);
                add_token(slang::parsing::TokenKind::Directive, define_raw, pos,
                          true, /*whitespace_sensitive=*/true,
                          CommentLexemeKind::None, false, false, false,
                          token.directiveKind());
                consume_text(define_raw, false);
                passthrough_end_ = define_end;
                return;
            }
        }

        // Remap user macro invocations (kind==Directive, directiveKind==MacroUsage) to
        // TokenKind::MacroUsage so downstream passes can distinguish them from PP
        // directives (ifdef/endif/else/define/…) that must stay on their own line.
        if (directive && token.directiveKind() == slang::syntax::SyntaxKind::MacroUsage) {
            kind = slang::parsing::TokenKind::MacroUsage;
            directive = false;
        }

        // Keep preprocessor directive lines atomic.  Slang lexes directive
        // keywords and directive operands as separate tokens; formatting them
        // independently can change non-whitespace content (`ifdef FOO` ->
        // ``ifdef\nFOO`).  Macro usages were remapped above and intentionally
        // remain ordinary tokens.
        if (directive) {
            size_t line_end = conditional_directive_end(token, pos);
            if (line_end == std::string::npos)
                line_end = source_.find('\n', pos);
            if (line_end == std::string::npos)
                line_end = source_.size();
            std::string_view directive_raw(source_.data() + pos, line_end - pos);
            add_token(kind, directive_raw, pos, true, false,
                      CommentLexemeKind::None, false, false, false,
                      token.directiveKind());
            consume_text(directive_raw, false);
            passthrough_end_ = line_end;
            return;
        }

        add_token(kind, raw, pos, directive, false);
        consume_text(raw, false);
    }

    // The conditional-directive kind a conflict marker at `pos` stands for,
    // or Unknown.  A marker is seven of its character at column 0, followed
    // by a space or the end of the line, as git writes it.
    slang::syntax::SyntaxKind conflict_marker_kind(size_t pos) const {
        using SK = slang::syntax::SyntaxKind;
        if (col_ != 0 || pos + 7 > source_.size())
            return SK::Unknown;
        const char c = source_[pos];
        const SK kind = c == '<' ? SK::IfDefDirective :
                        c == '|' || c == '=' ? SK::ElseDirective :
                        c == '>' ? SK::EndIfDirective : SK::Unknown;
        if (kind == SK::Unknown || source_.compare(pos, 7, std::string(7, c)) != 0)
            return SK::Unknown;
        const size_t after = pos + 7;
        if (after < source_.size() && source_[after] != ' ' && source_[after] != '\r' &&
            source_[after] != '\n')
            return SK::Unknown;
        return kind;
    }

    // A conditional directive ends with its own operand, not with the line:
    // `` `ifdef NAME `` / `` `ifndef NAME `` / `` `elsif NAME `` take one
    // identifier, `` `else `` / `` `endif `` take none.  Swallowing the rest of
    // the line made `` reg [`ifdef W 63 `else 31 `endif :0] r; `` one token,
    // hiding its `]` -- bracket depth never closed and every later spacing
    // rule acted as if it were inside a dimension.  The keyword and its name
    // stay one token, so `` `ifdef FOO `` still cannot be split apart.
    // Returns npos for every other directive, which keeps its line.
    size_t conditional_directive_end(const slang::parsing::Token& token, size_t pos) const {
        using SK = slang::syntax::SyntaxKind;
        const SK k = token.directiveKind();
        const size_t keyword_end = pos + token.rawText().size();
        if (k == SK::ElseDirective || k == SK::EndIfDirective)
            return keyword_end;
        if (k != SK::IfDefDirective && k != SK::IfNDefDirective && k != SK::ElsIfDirective)
            return std::string::npos;
        size_t p = keyword_end;
        while (p < source_.size() && (source_[p] == ' ' || source_[p] == '\t'))
            ++p;
        const size_t name = p;
        auto is_name_char = [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
        };
        while (p < source_.size() && is_name_char(source_[p]))
            ++p;
        if (p == name || std::isdigit(static_cast<unsigned char>(source_[name])))
            return std::string::npos;
        // `` `ifdef X \ `` -- the `\` continues the directive's line, so it
        // stays in the directive's token, on that line.
        size_t q = p;
        while (q < source_.size() && (source_[q] == ' ' || source_[q] == '\t'))
            ++q;
        if (q < source_.size() && source_[q] == '\\') {
            size_t r = q + 1;
            while (r < source_.size() && (source_[r] == ' ' || source_[r] == '\t' || source_[r] == '\r'))
                ++r;
            if (r == source_.size() || source_[r] == '\n')
                return std::string::npos;
        }
        return p;
    }

    // Inside a UDP `table`, fold the symbols of each row into one token (see
    // LexemeFacts::is_table_row).  A row ends at its `;`, which stays a token
    // of its own so every "where does this item end" question still sees it.
    // A comment and a directive are tokens as anywhere else, so the token ends
    // before one, and with its source line: a row may have several.  Returns
    // false when the token is no symbol of a row.
    bool add_table_row(const slang::parsing::Token& token) {
        using TKind = slang::parsing::TokenKind;
        if (token.kind == TKind::TableKeyword) {
            in_table_ = true;
            return false;
        }
        if (!in_table_ || !token.location().valid())
            return false;
        if (token.kind == TKind::EndTableKeyword || token.kind == TKind::EndOfFile) {
            in_table_ = false;
            return false;
        }
        const size_t pos = token.location().offset();
        const bool directive = token.kind == TKind::Directive &&
                               token.directiveKind() != slang::syntax::SyntaxKind::MacroUsage;
        if (token.kind == TKind::Semicolon || directive ||
            conflict_marker_kind(pos) != slang::syntax::SyntaxKind::Unknown || !in_table_row(pos))
            return false;
        size_t end = pos; // past the last symbol
        for (size_t p = pos; p < source_.size() && source_[p] != ';' && source_[p] != '\n' &&
                             comment_end_at(p) == npos; ++p)
            if (!std::isspace(static_cast<unsigned char>(source_[p])))
                end = p + 1;
        consume_gap_to(pos);
        std::string_view row(source_.data() + pos, end - pos);
        add_token(TKind::Unknown, row, pos, false, false);
        tokens_.back().lex.is_table_row = true;
        consume_text(row, false);
        passthrough_end_ = end;
        return true;
    }
    // Is `pos` in a row: does a `;` follow it before the table's end, not
    // counting what comments hold?  The answer is that of every position up
    // to the one that gave it.
    bool in_table_row(size_t pos) {
        if (pos < table_scan_end_)
            return table_scan_row_;
        size_t p = pos;
        while (p < source_.size() && source_[p] != ';' && source_.compare(p, 8, "endtable") != 0) {
            const size_t comment = comment_end_at(p);
            p = comment == npos ? p + 1 : comment;
        }
        table_scan_end_ = p;
        table_scan_row_ = p < source_.size() && source_[p] == ';';
        return table_scan_row_;
    }
    // The end of the comment that starts at `p`, or npos when none does.
    size_t comment_end_at(size_t p) const {
        if (source_.compare(p, 2, "//") == 0)
            return line_end_after(p);
        return source_.compare(p, 2, "/*") == 0 ? block_comment_end_after(p + 2) : npos;
    }

    void add_raw_until_token(const slang::parsing::Token& token) {
        std::string_view raw = token.rawText();
        size_t pos = token.location().valid() ? token.location().offset() : find_from_cursor(raw);
        size_t end = pos + raw.size();
        if (end < cursor_)
            return;
        consume_disabled_region_boundary_newline(end);
        std::string_view raw_chunk(source_.data() + cursor_, end - cursor_);
        if (raw_chunk.empty())
            return;
        add_token(token.kind, raw_chunk, cursor_,
                  token.kind == slang::parsing::TokenKind::Directive, true,
                  CommentLexemeKind::None, false, false, false,
                  token.kind == slang::parsing::TokenKind::Directive
                      ? token.directiveKind()
                      : slang::syntax::SyntaxKind::Unknown);
        consume_text(raw_chunk, false);
    }

    bool is_escaped_in_string(size_t pos) const {
        size_t slash_count = 0;
        while (pos > 0 && source_[pos - 1] == '\\') {
            --pos;
            ++slash_count;
        }
        return (slash_count % 2) != 0;
    }

    size_t line_end_after(size_t pos) const {
        while (pos < source_.size() && source_[pos] != '\n')
            ++pos;
        if (pos < source_.size())
            ++pos;
        return pos;
    }

    size_t block_comment_end_after(size_t pos) const {
        // pos points just after the opening "/*".
        while (pos + 1 < source_.size()) {
            if (source_[pos] == '*' && source_[pos + 1] == '/')
                return pos + 2;
            ++pos;
        }
        return source_.size();
    }

    size_t find_format_on_region_end(size_t start) const {
        bool in_string = false;
        for (size_t pos = start; pos < source_.size(); ++pos) {
            const char c = source_[pos];
            if (in_string) {
                if (c == '"' && !is_escaped_in_string(pos))
                    in_string = false;
                continue;
            }
            if (c == '"') {
                in_string = true;
                continue;
            }
            if (c != '/' || pos + 1 >= source_.size())
                continue;

            if (source_[pos + 1] == '/') {
                const size_t end = line_end_after(pos + 2);
                const size_t comment_end = (end > pos && source_[end - 1] == '\n') ? end - 1 : end;
                std::string_view comment(source_.data() + pos, comment_end - pos);
                if (is_format_marker(comment, format_on_re_, opts_.format_on_comment_pattern))
                    return end;
                pos = end == 0 ? pos : end - 1;
                continue;
            }

            if (source_[pos + 1] == '*') {
                const size_t comment_end = block_comment_end_after(pos + 2);
                std::string_view comment(source_.data() + pos, comment_end - pos);
                if (is_format_marker(comment, format_on_re_, opts_.format_on_comment_pattern)) {
                    size_t end = comment_end;
                    if (end < source_.size() && source_[end] == '\r' &&
                        end + 1 < source_.size() && source_[end + 1] == '\n')
                        end += 2;
                    else if (end < source_.size() && source_[end] == '\n')
                        ++end;
                    return end;
                }
                pos = comment_end == 0 ? pos : comment_end - 1;
            }
        }
        return source_.size();
    }

    // The conditional directives of `body` that do not open and close inside
    // it, in source order: every `elsif/`else/`endif with no open chain in the
    // body, then, for each chain the body leaves open, its `ifdef/`ifndef and
    // its own `elsif/`else.  A chain that opens and closes in the body
    // contributes nothing.
    static std::vector<slang::syntax::SyntaxKind> hidden_directives(std::string_view body) {
        using SK = slang::syntax::SyntaxKind;
        SourceTextLexer lexer(body);
        std::vector<SK> hidden;
        std::vector<std::vector<SK>> open; // each open chain's directives so far
        for (auto token = lexer.lex(); token.kind != slang::parsing::TokenKind::EndOfFile; token = lexer.lex()) {
            if (token.kind != slang::parsing::TokenKind::Directive)
                continue;
            const SK dk = token.directiveKind();
            if (dk == SK::IfDefDirective || dk == SK::IfNDefDirective)
                open.push_back({dk});
            else if (dk == SK::ElsIfDirective || dk == SK::ElseDirective) {
                if (open.empty())
                    hidden.push_back(dk);
                else
                    open.back().push_back(dk);
            } else if (dk == SK::EndIfDirective) {
                if (open.empty())
                    hidden.push_back(dk);
                else
                    open.pop_back();
            }
        }
        for (const auto& chain : open)
            hidden.insert(hidden.end(), chain.begin(), chain.end());
        return hidden;
    }

    // See LexemeFacts::disabled_region_scope_keywords.  Lexed, so a `begin`
    // in a comment or a string is no keyword.
    static std::vector<slang::parsing::TokenKind> unmatched_block_keywords(std::string_view body) {
        using TKind = slang::parsing::TokenKind;
        // The body's code tokens; a directive line, a macro body included,
        // opens nothing where it is written (`` `define START begin ``).
        // Of a conditional only the first branch counts: `` `ifdef A
        // module top(input a); `else module top(input b); `endif `` opens
        // one module, as the code after it is written for.
        std::vector<TKind> ks;
        {
            using SK = slang::syntax::SyntaxKind;
            SourceTextLexer lexer(body);
            TKind prev = TKind::Unknown;
            bool in_directive = false;
            std::vector<bool> later_branch;  // per open conditional
            size_t skipping = 0;             // open conditionals in a later branch
            for (auto token = lexer.lex(); token.kind != TKind::EndOfFile; prev = token.kind, token = lexer.lex()) {
                bool new_line = false;
                for (const auto& trivia : token.trivia())
                    new_line = new_line || trivia.kind == slang::parsing::TriviaKind::EndOfLine;
                if (new_line && prev != TKind::LineContinuation)
                    in_directive = false;
                if (token.kind == TKind::Directive && token.directiveKind() != SK::MacroUsage) {
                    in_directive = true;
                    const SK dk = token.directiveKind();
                    if (dk == SK::IfDefDirective || dk == SK::IfNDefDirective) {
                        later_branch.push_back(false);
                    } else if ((dk == SK::ElsIfDirective || dk == SK::ElseDirective) && !later_branch.empty() &&
                               !later_branch.back()) {
                        later_branch.back() = true;
                        ++skipping;
                    } else if (dk == SK::EndIfDirective && !later_branch.empty()) {
                        if (later_branch.back())
                            --skipping;
                        later_branch.pop_back();
                    }
                }
                if (!in_directive && skipping == 0)
                    ks.push_back(token.kind);
            }
        }
        auto at = [&](size_t i) { return i < ks.size() ? ks[i] : TKind::Unknown; };
        // Which closer ends which opener, as the item parser pairs them.
        auto pairs = [](TKind closer, TKind opener) {
            switch (closer) {
            case TKind::EndKeyword: return opener == TKind::BeginKeyword;
            case TKind::JoinKeyword: case TKind::JoinAnyKeyword: case TKind::JoinNoneKeyword:
                return opener == TKind::ForkKeyword;
            case TKind::EndCaseKeyword:
                return opener == TKind::CaseKeyword || opener == TKind::CaseXKeyword ||
                       opener == TKind::CaseZKeyword || opener == TKind::RandCaseKeyword;
            case TKind::EndFunctionKeyword: return opener == TKind::FunctionKeyword;
            case TKind::EndTaskKeyword: return opener == TKind::TaskKeyword;
            case TKind::EndClassKeyword: return opener == TKind::ClassKeyword;
            case TKind::EndGenerateKeyword: return opener == TKind::GenerateKeyword;
            case TKind::EndGroupKeyword: return opener == TKind::CoverGroupKeyword;
            case TKind::EndPropertyKeyword: return opener == TKind::PropertyKeyword;
            case TKind::EndSequenceKeyword:
                return opener == TKind::SequenceKeyword || opener == TKind::RandSequenceKeyword;
            case TKind::EndClockingKeyword: return opener == TKind::ClockingKeyword;
            case TKind::EndSpecifyKeyword: return opener == TKind::SpecifyKeyword;
            case TKind::EndTableKeyword: return opener == TKind::TableKeyword;
            case TKind::EndCheckerKeyword: return opener == TKind::CheckerKeyword;
            case TKind::EndConfigKeyword: return opener == TKind::ConfigKeyword;
            case TKind::EndPrimitiveKeyword: return opener == TKind::PrimitiveKeyword;
            case TKind::EndModuleKeyword:
                return opener == TKind::ModuleKeyword || opener == TKind::MacromoduleKeyword;
            case TKind::EndInterfaceKeyword: return opener == TKind::InterfaceKeyword;
            case TKind::EndPackageKeyword: return opener == TKind::PackageKeyword;
            case TKind::EndProgramKeyword: return opener == TKind::ProgramKeyword;
            default: return false;
            }
        };
        static constexpr TKind kOpeners[] = {
            TKind::BeginKeyword, TKind::ForkKeyword, TKind::CaseKeyword, TKind::FunctionKeyword,
            TKind::TaskKeyword, TKind::ClassKeyword, TKind::GenerateKeyword, TKind::CoverGroupKeyword,
            TKind::PropertyKeyword, TKind::SequenceKeyword, TKind::ClockingKeyword, TKind::SpecifyKeyword,
            TKind::TableKeyword, TKind::CheckerKeyword, TKind::ConfigKeyword, TKind::PrimitiveKeyword,
            TKind::ModuleKeyword, TKind::InterfaceKeyword, TKind::PackageKeyword, TKind::ProgramKeyword};
        auto is_closer = [&](TKind k) {
            return std::any_of(std::begin(kOpeners), std::end(kOpeners), [&](TKind o) { return pairs(k, o); });
        };
        // The keywords that open a scope where they stand, read from their
        // neighbours as SyntaxPass reads them (is_prototype_at(),
        // opens_design_unit_at(), SyntaxPass::keyword_role()).  `prototype`
        // says the keyword follows `extern`, `pure`, `import` or `export`
        // and only qualifiers since.
        auto opens = [&](size_t i, bool prototype) {
            const TKind p = i > 0 ? ks[i - 1] : TKind::Unknown;
            switch (ks[i]) {
            // `disable fork;` / `wait fork;` name the forks.
            case TKind::ForkKeyword: return p != TKind::DisableKeyword && p != TKind::WaitKeyword;
            // `covergroup cg with function sample(...)` has no body.
            case TKind::FunctionKeyword: case TKind::TaskKeyword: return !prototype && p != TKind::WithKeyword;
            case TKind::ClassKeyword:
                return p != TKind::TypedefKeyword &&
                       !(p == TKind::InterfaceKeyword && i > 1 && ks[i - 2] == TKind::TypedefKeyword);
            case TKind::PropertyKeyword: case TKind::SequenceKeyword:
                return !has_trait(p, Assertion);
            case TKind::ClockingKeyword:
                return at(i + 1) == TKind::At || (at(i + 1) == TKind::Identifier && at(i + 2) == TKind::At);
            case TKind::ModuleKeyword: case TKind::MacromoduleKeyword: return p != TKind::ExternKeyword;
            case TKind::InterfaceKeyword:
                return p != TKind::ExternKeyword && p != TKind::VirtualKeyword &&
                       p != TKind::OpenParenthesis && p != TKind::Comma && at(i + 1) != TKind::ClassKeyword &&
                       at(i + 1) != TKind::Dot;
            default: return has_trait(ks[i], OpensUnconditionally);
            }
        };
        // A plain `end` never reaches past one of these to find its `begin`
        // (DeclarationScope), nor past a design unit.
        auto walls_generic_closer = [](TKind opener) {
            return has_trait(opener, DeclarationScope) || has_trait(opener, OuterOpen) ||
                   has_trait(opener, BlockDesignUnitOpen);
        };
        // The keywords left unmatched, in order.  A pair closed inside the
        // body drops out (it opens and closes nothing), so `open` holds the
        // body's still-open openers as indices into `out`.
        std::vector<TKind> out;
        std::vector<size_t> open;
        bool prototype = false;
        for (size_t i = 0; i < ks.size(); ++i) {
            const TKind k = ks[i];
            const bool proto_before = prototype;
            switch (k) {
            case TKind::ExternKeyword: case TKind::PureKeyword: case TKind::ImportKeyword:
            case TKind::ExportKeyword:
                prototype = true;
                break;
            case TKind::VirtualKeyword: case TKind::StaticKeyword: case TKind::ProtectedKeyword:
            case TKind::LocalKeyword: case TKind::ContextKeyword: case TKind::ForkJoinKeyword:
            case TKind::StringLiteral: case TKind::Identifier: case TKind::Equals:
                break;
            default:
                prototype = false;
            }
            if (opens(i, proto_before)) {
                open.push_back(out.size());
                out.push_back(k);
                continue;
            }
            if (!is_closer(k))
                continue;
            const bool generic = k == TKind::EndKeyword || k == TKind::JoinKeyword ||
                                 k == TKind::JoinAnyKeyword || k == TKind::JoinNoneKeyword ||
                                 k == TKind::EndCaseKeyword;
            size_t n = open.size();
            while (n > 0 && !pairs(k, out[open[n - 1]]) && !(generic && walls_generic_closer(out[open[n - 1]])))
                --n;
            if (n > 0 && pairs(k, out[open[n - 1]])) {
                out.resize(open[n - 1]);
                open.resize(n - 1);
            } else {
                // It closes something before the region, and with it
                // whatever the body left open inside that.
                out.push_back(k);
                open.clear();
            }
        }
        return out;
    }

    void collect_disabled_region_body() {
        consume_disabled_region_boundary_newline(source_.size());
        const size_t body_start = cursor_;
        const size_t body_end = find_format_on_region_end(body_start);
        if (body_end > body_start) {
            std::string_view raw_body(source_.data() + body_start, body_end - body_start);
            add_token(slang::parsing::TokenKind::Unknown, raw_body, body_start,
                      false, true, CommentLexemeKind::None,
                      false, false, true);
            tokens_.back().lex.disabled_region_scope_keywords = unmatched_block_keywords(raw_body);
            tokens_.back().lex.hidden_directives = hidden_directives(raw_body);
            consume_text(raw_body, false);
        }
        passthrough_end_ = std::max(passthrough_end_, body_end);
        disabled_ = false;
        just_entered_disabled_region_ = false;
    }

    void consume_disabled_region_boundary_newline(size_t end) {
        if (!just_entered_disabled_region_ || cursor_ >= end)
            return;

        // The format-off marker comment itself is still formatted normally and
        // WrapPass emits the line break after that comment.  The disabled raw
        // passthrough region starts immediately after the marker's source text,
        // so the first physical line ending belongs to the marker/region
        // boundary rather than to the raw disabled payload.  Consume exactly one
        // such boundary newline here, at collection time, instead of teaching
        // the renderer to inspect neighboring token semantics and delete bytes
        // from immutable token text.
        if (source_[cursor_] == '\r' && cursor_ + 1 < end && source_[cursor_ + 1] == '\n')
            consume_text(std::string_view(source_).substr(cursor_, 2), false);
        else if (source_[cursor_] == '\n')
            consume_text(std::string_view(source_).substr(cursor_, 1), false);
        just_entered_disabled_region_ = false;
    }
};

} // namespace svfmt
