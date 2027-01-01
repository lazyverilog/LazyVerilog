cmake_minimum_required(VERSION 3.28)
project(lazyverilog-lsp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)
include(CTest)

# -DLAZYVERILOG_SANITIZE=address,undefined: instrument every target, dependencies
# included (set before FetchContent so they see it).  Used by the nightly fuzz job.
set(LAZYVERILOG_SANITIZE "" CACHE STRING "Value for -fsanitize= on all targets (empty = off)")
if(LAZYVERILOG_SANITIZE)
    if(MSVC)
        message(FATAL_ERROR "LAZYVERILOG_SANITIZE needs GCC or Clang")
    endif()
    # No recovery: a UBSan report must fail the test that hit it, not just print.
    add_compile_options(-fsanitize=${LAZYVERILOG_SANITIZE} -fno-sanitize-recover=all
                        -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${LAZYVERILOG_SANITIZE})
endif()

# ──────────────────────────────────────────────────────────────────────────────
# LspCpp flags — MUST be set BEFORE FetchContent_MakeAvailable(LspCpp)
# LSPCPP_STANDALONE_ASIO: use vendored asio (third_party/asio) instead of Boost
# LSPCPP_USE_CPP17: use tl::optional instead of boost::optional
# ──────────────────────────────────────────────────────────────────────────────
set(LSPCPP_STANDALONE_ASIO ON CACHE BOOL "Use standalone asio (no Boost)" FORCE)
set(LSPCPP_USE_CPP17 ON CACHE BOOL "Use tl::optional instead of boost::optional" FORCE)
set(LSPCPP_BUILD_EXAMPLES OFF CACHE BOOL "Skip LspCpp examples" FORCE)
set(OPTIONAL_BUILD_TESTS OFF CACHE BOOL "Skip tl-optional tests" FORCE)

# LspCpp vendors ixwebsocket for optional WebSocket transport support.  This
# server talks JSON-RPC over stdin/stdout, so it does not need WebSocket
# per-message compression.  ixwebsocket enables ZLIB by default and Windows
# GitHub runners do not provide a CMake-discoverable ZLIB package out of the
# box, which breaks release builds before our own targets are configured.
# Disable it globally before FetchContent_MakeAvailable(LspCpp) so the vendored
# ixwebsocket subproject sees the cache option during its first configure pass.
set(USE_ZLIB OFF CACHE BOOL "Disable ixwebsocket zlib compression" FORCE)

# ──────────────────────────────────────────────────────────────────────────────
# External: toml++ (header-only, for lazyverilog.toml parsing)
# ──────────────────────────────────────────────────────────────────────────────
FetchContent_Declare(
    tomlplusplus
    GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git
    GIT_TAG        v3.4.0
)
FetchContent_MakeAvailable(tomlplusplus)

# ──────────────────────────────────────────────────────────────────────────────
# External: Catch2 (unit tests)
# ──────────────────────────────────────────────────────────────────────────────
FetchContent_Declare(
    Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG        v3.4.0
)
FetchContent_MakeAvailable(Catch2)

# ──────────────────────────────────────────────────────────────────────────────
# External: slang (SystemVerilog compiler/analyzer)
# ──────────────────────────────────────────────────────────────────────────────
set(SLANG_INCLUDE_TOOLS OFF CACHE BOOL "Skip slang tools" FORCE)
set(SLANG_INCLUDE_TESTS OFF CACHE BOOL "Skip slang tests" FORCE)
set(SLANG_INCLUDE_DOCS OFF CACHE BOOL "Skip slang docs" FORCE)
set(SLANG_INCLUDE_PYLIB OFF CACHE BOOL "Skip slang Python bindings" FORCE)
set(SLANG_INCLUDE_INSTALL OFF CACHE BOOL "Skip slang install targets" FORCE)
FetchContent_Declare(
    slang
    GIT_REPOSITORY https://github.com/MikePopoloski/slang.git
    GIT_TAG        v12.2
)
FetchContent_MakeAvailable(slang)

# src/user_pattern.cpp uses the boost::regex that slang fetches.  Say so here,
# so that a slang without it fails now and not at an include.
if(SLANG_USE_SYSTEM_BOOST)
    # slang found it in a directory of its own; its targets are not seen here.
    find_package(Boost 1.87.0 CONFIG REQUIRED)
else()
    FetchContent_GetProperties(boost_regex)
    if(NOT EXISTS "${boost_regex_SOURCE_DIR}/include/boost/regex.hpp")
        message(FATAL_ERROR "slang no longer brings boost::regex; fetch it here for src/user_pattern.cpp.")
    endif()
endif()
if(NOT TARGET Boost::headers)
    message(FATAL_ERROR "slang no longer defines Boost::headers, which src/user_pattern.cpp needs.")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch (MinGW only): slang's SourceManager locks a std::shared_mutex on every
# lookup, and MinGW's is a winpthreads rwlock that serializes across threads;
# swap it for an SRWLOCK.  See cmake/slang/SourceManagerMutex.h.  MSVC and the
# other platforms keep std::shared_mutex and an unpatched tree.
# ──────────────────────────────────────────────────────────────────────────────
if(MINGW)
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/slang/SourceManagerMutex.h"
                   "${slang_SOURCE_DIR}/include/slang/text/SourceManagerMutex.h" COPYONLY)
    foreach(_sm_file include/slang/text/SourceManager.h source/text/SourceManager.cpp)
        file(READ "${slang_SOURCE_DIR}/${_sm_file}" _sm_content)
        string(FIND "${_sm_content}" "SourceManagerMutex" _sm_done)
        if(_sm_done EQUAL -1)
            string(REPLACE "std::shared_mutex" "SourceManagerMutex" _sm_content "${_sm_content}")
            string(REPLACE "#include <shared_mutex>"
                   "#include <shared_mutex>\n#include \"slang/text/SourceManagerMutex.h\""
                   _sm_content "${_sm_content}")
            file(WRITE "${slang_SOURCE_DIR}/${_sm_file}" "${_sm_content}")
        endif()
    endforeach()
    # Every mention must be swapped in both files: a lock type left behind in
    # one (e.g. the .cpp's `is_same_v<TLock, std::shared_lock<...>>`) would
    # silently take a different path than the header expects.
    file(READ "${slang_SOURCE_DIR}/include/slang/text/SourceManager.h" _sm_header)
    file(READ "${slang_SOURCE_DIR}/source/text/SourceManager.cpp" _sm_source)
    string(FIND "${_sm_header}" "slang/text/SourceManagerMutex.h" _sm_include)
    string(FIND "${_sm_header}" "mutable SourceManagerMutex mutex;" _sm_member)
    string(FIND "${_sm_header}" "std::shared_mutex" _sm_left_header)
    string(FIND "${_sm_source}" "std::shared_mutex" _sm_left_source)
    if(_sm_include EQUAL -1 OR _sm_member EQUAL -1 OR NOT _sm_left_header EQUAL -1
       OR NOT _sm_left_source EQUAL -1)
        message(FATAL_ERROR "Could not patch slang's SourceManager mutex; re-derive the patch.")
    endif()
    target_sources(slang_slang PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/slang/SourceManagerMutex.cpp")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: give SourceManager the line an editor addresses.  getLineNumber()
# applies `line directives; see cmake/slang/SourceManagerFileLine.cpp.  Its lock
# is spelled with CTAD, so this applies before or after the MinGW swap above.
# ──────────────────────────────────────────────────────────────────────────────
set(_file_line_decl "size_t getFileLineNumber(SourceLocation location) const;")
file(READ "${slang_SOURCE_DIR}/include/slang/text/SourceManager.h" _sm_header)
string(FIND "${_sm_header}" "${_file_line_decl}" _file_line_done)
if(_file_line_done EQUAL -1)
    set(_line_decl "size_t getLineNumber(SourceLocation location) const;")
    set(_line_def "size_t SourceManager::getColumnNumber(SourceLocation location) const {")
    file(READ "${slang_SOURCE_DIR}/source/text/SourceManager.cpp" _sm_source)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/cmake/slang/SourceManagerFileLine.cpp" _file_line_def)
    string(FIND "${_sm_header}" "${_line_decl}" _line_decl_at)
    string(FIND "${_sm_source}" "${_line_def}" _line_def_at)
    if(_line_decl_at EQUAL -1 OR _line_def_at EQUAL -1)
        message(FATAL_ERROR "Could not patch slang's SourceManager file line number; re-derive the patch.")
    endif()
    string(REPLACE "${_line_decl}"
           "${_line_decl}\n\n    /// lazyverilog patch: see cmake/slang/SourceManagerFileLine.cpp.\n    ${_file_line_decl}"
           _sm_header "${_sm_header}")
    string(REPLACE "${_line_def}" "${_file_line_def}${_line_def}" _sm_source "${_sm_source}")
    file(WRITE "${slang_SOURCE_DIR}/include/slang/text/SourceManager.h" "${_sm_header}")
    file(WRITE "${slang_SOURCE_DIR}/source/text/SourceManager.cpp" "${_sm_source}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: a line ends at its \n, here as in an editor and in all of src/.  slang
# ends one at a \r of its own as well, so the lines after a stray one were off by
# one: each place that was looked up in the text was in another line.
# ──────────────────────────────────────────────────────────────────────────────
file(READ "${slang_SOURCE_DIR}/source/text/SourceManager.cpp" _sm_source)
string(FIND "${_sm_source}" "lazyverilog patch: a line ends at its" _sm_line_done)
if(_sm_line_done EQUAL -1)
    set(_sm_line_back "fd->mem[lineStart - 1] != '\\n' && fd->mem[lineStart - 1] != '\\r'")
    set(_sm_byte_back "fd->mem[byteOffset - 1] != '\\n' && fd->mem[byteOffset - 1] != '\\r'")
    set(_sm_starts "        if (ptr[0] == '\\n' || ptr[0] == '\\r') {
            // if we see \\r\\n or \\n\\r skip both chars
            if ((ptr[1] == '\\n' || ptr[1] == '\\r') && ptr[0] != ptr[1])
                ptr++;
")
    foreach(_sm_anchor _sm_line_back _sm_byte_back _sm_starts)
        string(FIND "${_sm_source}" "${${_sm_anchor}}" _sm_at)
        if(_sm_at EQUAL -1)
            message(FATAL_ERROR "Could not patch what ends a line for slang (${_sm_anchor}); re-derive the patch.")
        endif()
    endforeach()
    string(REPLACE "${_sm_line_back}" "fd->mem[lineStart - 1] != '\\n'" _sm_source "${_sm_source}")
    string(REPLACE "${_sm_byte_back}" "fd->mem[byteOffset - 1] != '\\n'" _sm_source "${_sm_source}")
    string(REPLACE "${_sm_starts}"
           "        // lazyverilog patch: a line ends at its \\n.\n        if (ptr[0] == '\\n') {\n"
           _sm_source "${_sm_source}")
    file(WRITE "${slang_SOURCE_DIR}/source/text/SourceManager.cpp" "${_sm_source}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: bytes that are not UTF-8 take nothing along.  slang skips as many bytes
# as the first one promises, so the last byte of a Korean comment in EUC-KR took
# the `*` of its `*/`, and the rest of the file was a comment; of a string, the
# closing quote.
# ──────────────────────────────────────────────────────────────────────────────
file(READ "${slang_SOURCE_DIR}/source/parsing/Lexer.cpp" _lx_source)
string(FIND "${_lx_source}" "lazyverilog patch: one byte that is not UTF-8" _lx_done)
if(_lx_done EQUAL -1)
    set(_lx_old "        // if error, trim next pointer so that control char is read as next char
        if ((computedLen > 1) && (curr[1] < 0x20))
            sourceBuffer = curr + 1;
        else if ((computedLen > 2) && (curr[2] < 0x20))
            sourceBuffer = curr + 2;
        else if ((computedLen > 3) && (curr[3] < 0x20))
            sourceBuffer = curr + 3;
")
    string(FIND "${_lx_source}" "${_lx_old}" _lx_at)
    if(_lx_at EQUAL -1)
        message(FATAL_ERROR "Could not patch slang's reading of bytes that are not UTF-8; re-derive the patch.")
    endif()
    string(REPLACE "${_lx_old}"
           "        // lazyverilog patch: one byte that is not UTF-8 is skipped alone.\n        sourceBuffer = curr + 1;\n        computedLen = 1;\n"
           _lx_source "${_lx_source}")
    file(WRITE "${slang_SOURCE_DIR}/source/parsing/Lexer.cpp" "${_lx_source}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: an unterminated `include "name has no closing quote, but slang strips
# one anyway.  The last byte of the name goes, which can split a UTF-8 sequence:
# the "could not open" message is then undecodable JSON (found by the nightly
# fuzz).  Strip the closing delimiter only when it is there, and size the
# too-short check to match.
# ──────────────────────────────────────────────────────────────────────────────
file(READ "${slang_SOURCE_DIR}/source/parsing/Preprocessor.cpp" _pp_source)
string(FIND "${_pp_source}" "lazyverilog patch: unterminated include" _pp_done)
if(_pp_done EQUAL -1)
    set(_pp_old_check "if (path.length() < 3) {")
    set(_pp_old_strip "path = path.substr(1, path.length() - 2);")
    string(FIND "${_pp_source}" "${_pp_old_check}" _pp_check_at)
    string(FIND "${_pp_source}" "${_pp_old_strip}" _pp_strip_at)
    if(_pp_check_at EQUAL -1 OR _pp_strip_at EQUAL -1)
        message(FATAL_ERROR "Could not patch slang's include delimiter strip; re-derive the patch.")
    endif()
    string(REPLACE "${_pp_old_check}"
           "// lazyverilog patch: unterminated include has no closing delimiter.\n    const size_t closingDelim = path.length() >= 2 && path.back() == (path[0] == '<' ? '>' : '\"') ? 1 : 0;\n    if (path.length() < 2 + closingDelim) {"
           _pp_source "${_pp_source}")
    string(REPLACE "${_pp_old_strip}"
           "path = path.substr(1, path.length() - 1 - closingDelim);"
           _pp_source "${_pp_source}")
    file(WRITE "${slang_SOURCE_DIR}/source/parsing/Preprocessor.cpp" "${_pp_source}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: a macro argument like `A(7a`b) looped forever.  The implicit concat of
# 7 and a made slang also try a + `b, which re-lexes into the same two tokens,
# yet counted `b as a newly formed macro, so argument pre-expansion never
# ended and memory grew without bound (found by the nightly fuzz).  Treat a
# concat that re-lexes into the same two tokens as no concat.  Upstream:
# https://github.com/MikePopoloski/slang/issues/2207 (PR #2208); drop this
# once the pinned slang has it.
# ──────────────────────────────────────────────────────────────────────────────
file(READ "${slang_SOURCE_DIR}/source/parsing/Preprocessor_macros.cpp" _pm_source)
string(FIND "${_pm_source}" "lazyverilog patch: concat that joins nothing" _pm_done)
if(_pm_done EQUAL -1)
    set(_pm_old "                                      right, results)) {\n            return false;\n        }\n\n        targetBuf.pop_back();")
    string(FIND "${_pm_source}" "${_pm_old}" _pm_at)
    if(_pm_at EQUAL -1)
        message(FATAL_ERROR "Could not patch slang's macro concat loop; re-derive the patch.")
    endif()
    string(REPLACE "${_pm_old}"
           "                                      right, results)) {\n            return false;\n        }\n\n        // lazyverilog patch: concat that joins nothing is no concat.\n        if (results.size() == 2 && results[0].rawText() == targetBuf.back().rawText() &&\n            results[1].rawText() == right.rawText()) {\n            return false;\n        }\n\n        targetBuf.pop_back();"
           _pm_source "${_pm_source}")
    file(WRITE "${slang_SOURCE_DIR}/source/parsing/Preprocessor_macros.cpp" "${_pm_source}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: the parameter list of a `define may go on after a `\` like its text
# does.  slang took the `\` for a missing name, dropped the macro, and nothing
# a use of it declares was known.  The `\` in the arguments of a use, which slang
# reads the same way, is skipped as well.
# ──────────────────────────────────────────────────────────────────────────────
file(READ "${slang_SOURCE_DIR}/source/parsing/Preprocessor_macros.cpp" _pm_source)
string(FIND "${_pm_source}" "lazyverilog patch: a parameter list goes on" _pm_done)
if(_pm_done EQUAL -1)
    set(_pm_old "        return buffer[currentIndex];\n    return pp.peek();\n")
    string(FIND "${_pm_source}" "${_pm_old}" _pm_at)
    if(_pm_at EQUAL -1)
        message(FATAL_ERROR "Could not patch slang's macro parameter list; re-derive the patch.")
    endif()
    string(REPLACE "${_pm_old}"
           "        return buffer[currentIndex];\n\n    // lazyverilog patch: a parameter list goes on after a line continuation,\n    // and so do the arguments of a use.\n    while (pp.inMacroBody && pp.peek().kind == TokenKind::LineContinuation) {\n        pp.consume();\n        const auto trivia = pp.peek().trivia();\n        if (!trivia.empty() && trivia[0].kind == TriviaKind::EndOfLine)\n            pp.currentToken = pp.currentToken.withTrivia(\n                pp.alloc, pp.alloc.copyFrom(std::span(trivia.data() + 1, trivia.size() - 1)));\n    }\n    return pp.peek();\n"
           _pm_source "${_pm_source}")
    file(WRITE "${slang_SOURCE_DIR}/source/parsing/Preprocessor_macros.cpp" "${_pm_source}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: a macro use whose arguments never end (`A(x[` with no `]`, or no `)`)
# is not expanded.  It has taken in the rest of the file, and slang copied and
# stringified all of that once for each place the macro writes the argument:
# an 80 KB file took 65 times as long to parse, and gigabytes under ASan (found
# by the nightly fuzz).  The arguments stay in the tree, as those of an unknown
# macro do.
# ──────────────────────────────────────────────────────────────────────────────
file(READ "${slang_SOURCE_DIR}/source/parsing/Preprocessor_macros.cpp" _pm_source)
string(FIND "${_pm_source}" "lazyverilog patch: arguments that never end" _pm_done)
if(_pm_done EQUAL -1)
    set(_pm_old "        actualArgs = MacroParser(*this).parseActualArgumentList(directive);\n        if (!actualArgs)\n            return {nullptr, Trivia()};\n")
    string(FIND "${_pm_source}" "${_pm_old}" _pm_at)
    if(_pm_at EQUAL -1)
        message(FATAL_ERROR "Could not patch slang's unterminated macro arguments; re-derive the patch.")
    endif()
    string(REPLACE "${_pm_old}"
           "${_pm_old}\n        // lazyverilog patch: arguments that never end took in the rest of the file.\n        if (actualArgs->closeParen.isMissing())\n            return {actualArgs, Trivia()};\n"
           _pm_source "${_pm_source}")
    file(WRITE "${slang_SOURCE_DIR}/source/parsing/Preprocessor_macros.cpp" "${_pm_source}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: tell which tokens became a part of another one, and where that one stands.
# In `define M(E) int get_``E; the argument of `M(a) is no use of a, and get_a is
# written by the macro; so is one that a number takes for its digits, `define H(N)
# 8'h N.  A `` gives what it joins the location of the first part, and nothing else
# says that the others were not used as they are; digits have no such place.
# ──────────────────────────────────────────────────────────────────────────────
# splice_before(<file> <anchor> <text>): once, however often this is configured.
function(lazyverilog_splice_before file anchor text)
    file(READ "${slang_SOURCE_DIR}/${file}" _source)
    string(FIND "${_source}" "${text}" _done)
    if(NOT _done EQUAL -1)
        return()
    endif()
    string(FIND "${_source}" "${anchor}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR "Could not patch slang's ${file} to tell what a macro joined; re-derive the patch.")
    endif()
    string(REPLACE "${anchor}" "${text}${anchor}" _source "${_source}")
    file(WRITE "${slang_SOURCE_DIR}/${file}" "${_source}")
endfunction()
lazyverilog_splice_before("include/slang/parsing/PreprocessorMetadata.h"
    "    /// The macros that were defined at the end of preprocessing."
    "    /// lazyverilog patch: a token that became a part of another, at an offset in it.\n    struct Pasted {\n        SourceLocation part, whole;\n        size_t offset;\n        auto operator<=>(const Pasted&) const = default;\n    };\n    std::vector<Pasted> pasted;\n\n")
lazyverilog_splice_before("source/parsing/Preprocessor_macros.cpp"
    "        targetBuf.pop_back();\n\n        for (auto& newToken : results) {"
    "        // lazyverilog patch: tell what was joined.\n        if (!stringify && results[0].rawText() != targetBuf.back().rawText()) {\n            const auto whole = targetBuf.back().location();\n            pp.metadata.pasted.push_back({whole, whole, 0});\n            pp.metadata.pasted.push_back(\n                {right.location(), whole, targetBuf.back().rawText().size()});\n        }\n\n")
lazyverilog_splice_before("include/slang/parsing/NumberParser.h"
    "            int index = append(next, count == 1);\n"
    "            // lazyverilog patch: tell what is no name but digits.\n            if constexpr (!RequireSameLine) {\n                auto& pp = stream.getPP();\n                if (next.kind == TokenKind::Identifier &&\n                    (!next.trivia().empty() || pp.sourceManager.isMacroLoc(next.location())))\n                    pp.metadata.pasted.push_back({next.location(), SourceLocation(), 0});\n            }\n")

# ──────────────────────────────────────────────────────────────────────────────
# Patch: implicit nets in a port connection.  slang v12.2 searched the whole
# connection expression for undeclared names and made each an implicit net --
# also an assignment pattern's member keys (`.ex_i(excp_t'{valid: 1'b0})`),
# array method iterators (`.p(a.sum(x) with (x * 2))`, which then failed as an
# automatic in a non-procedural context) and `matches` pattern variables.
# Upstream 9692cc3 (after v12.2) rewrote the search's visitor; splice its
# visitor (cmake/slang/ImplicitNetVisitor.inc) over v12.2's.  Drop this once
# the pinned slang has it.
# ──────────────────────────────────────────────────────────────────────────────
file(READ "${slang_SOURCE_DIR}/source/ast/Expression.cpp" _in_source)
string(FIND "${_in_source}" "lazyverilog patch: implicit net search" _in_done)
if(_in_done EQUAL -1)
    string(FIND "${_in_source}" "void Expression::findPotentiallyImplicitNets(" _in_fn)
    set(_in_begin_text "    struct Visitor : public SyntaxVisitor<Visitor> {")
    set(_in_end_text "    Visitor visitor(context, results);")
    set(_in_begin -1)
    set(_in_end -1)
    if(NOT _in_fn EQUAL -1)
        string(SUBSTRING "${_in_source}" ${_in_fn} -1 _in_tail)
        string(FIND "${_in_tail}" "${_in_begin_text}" _in_begin)
        string(FIND "${_in_tail}" "${_in_end_text}" _in_end)
    endif()
    if(_in_fn EQUAL -1 OR _in_begin EQUAL -1 OR _in_end EQUAL -1 OR _in_end LESS _in_begin)
        message(FATAL_ERROR "Could not patch slang's implicit net search; re-derive the patch.")
    endif()
    math(EXPR _in_begin "${_in_fn} + ${_in_begin}")
    math(EXPR _in_end "${_in_fn} + ${_in_end}")
    string(SUBSTRING "${_in_source}" 0 ${_in_begin} _in_head)
    string(SUBSTRING "${_in_source}" ${_in_end} -1 _in_rest)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/cmake/slang/ImplicitNetVisitor.inc" _in_visitor)
    file(WRITE "${slang_SOURCE_DIR}/source/ast/Expression.cpp" "${_in_head}${_in_visitor}${_in_rest}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: an array method's iterator outside procedural code.  `assign w =
# arr.sum(x) with (x * 2);` and `.p(arr.sum(e) with (e * 2))` -- slang v12.2
# called `x` an automatic variable referred to from a non-procedural context,
# an error, though the iterator lives only while the method runs.  A foreach
# loop variable still is one.  Backport of upstream b66176e (after v12.2);
# drop this once the pinned slang has it.
# ──────────────────────────────────────────────────────────────────────────────
set(_it_header "${slang_SOURCE_DIR}/include/slang/ast/symbols/VariableSymbols.h")
set(_it_symbols "${slang_SOURCE_DIR}/source/ast/symbols/VariableSymbols.cpp")
set(_it_exprs "${slang_SOURCE_DIR}/source/ast/expressions/MiscExpressions.cpp")
file(READ "${_it_header}" _it_header_source)
string(FIND "${_it_header_source}" "bool isLoopVariable" _it_done)
if(_it_done EQUAL -1)
    file(READ "${_it_symbols}" _it_symbols_source)
    file(READ "${_it_exprs}" _it_exprs_source)
    set(_it_h_old "    std::string_view indexMethodName;\n")
    set(_it_h_new "    std::string_view indexMethodName;\n\n    /// lazyverilog patch (upstream b66176e): a foreach loop variable, not an\n    /// iterator that lives only for one expression (an array method's `with`).\n    bool isLoopVariable = false;\n")
    set(_it_s_old "    TempVarSymbol(SymbolKind::Iterator, name, loc, VariableLifetime::Automatic),\n    arrayType(arrayType) {")
    set(_it_s_new "    TempVarSymbol(SymbolKind::Iterator, name, loc, VariableLifetime::Automatic),\n    arrayType(arrayType), isLoopVariable(true) {")
    set(_it_e1_old "        auto& var = symbol.as<VariableSymbol>();\n        if (symbol.kind == SymbolKind::ClassProperty) {")
    set(_it_e1_new "        auto& var = symbol.as<VariableSymbol>();\n\n        // lazyverilog patch (upstream b66176e): pattern variables and iterators that\n        // live only for one expression can be referenced where automatics cannot.\n        const bool isExprScopedTemp = var.kind == SymbolKind::PatternVar ||\n                                      (var.kind == SymbolKind::Iterator &&\n                                       !var.as<IteratorSymbol>().isLoopVariable);\n\n        if (symbol.kind == SymbolKind::ClassProperty) {")
    set(_it_e2_old "flags.has(DisallowedAutoVarContexts) &&\n                 var.kind != SymbolKind::PatternVar) {")
    set(_it_e2_new "flags.has(DisallowedAutoVarContexts) &&\n                 !isExprScopedTemp) {")
    foreach(_it_pair "_it_header_source;_it_h_old" "_it_symbols_source;_it_s_old" "_it_exprs_source;_it_e1_old"
                     "_it_exprs_source;_it_e2_old")
        list(GET _it_pair 0 _it_src)
        list(GET _it_pair 1 _it_old)
        string(FIND "${${_it_src}}" "${${_it_old}}" _it_at)
        string(FIND "${${_it_src}}" "${${_it_old}}" _it_last REVERSE)
        if(_it_at EQUAL -1 OR NOT _it_at EQUAL _it_last)
            message(FATAL_ERROR "Could not patch slang's expression-scoped iterators; re-derive the patch.")
        endif()
    endforeach()
    string(REPLACE "${_it_h_old}" "${_it_h_new}" _it_header_source "${_it_header_source}")
    string(REPLACE "${_it_s_old}" "${_it_s_new}" _it_symbols_source "${_it_symbols_source}")
    string(REPLACE "${_it_e1_old}" "${_it_e1_new}" _it_exprs_source "${_it_exprs_source}")
    string(REPLACE "${_it_e2_old}" "${_it_e2_new}" _it_exprs_source "${_it_exprs_source}")
    file(WRITE "${_it_header}" "${_it_header_source}")
    file(WRITE "${_it_symbols}" "${_it_symbols_source}")
    file(WRITE "${_it_exprs}" "${_it_exprs_source}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: readHeader() builds a std::filesystem::path from the include name,
# which throws on Windows when the name does not convert (malformed UTF-8 on
# MinGW, a character outside the ANSI code page on MSVC).  Nothing above
# catches it, so one bad `include aborted the whole parse.  Report the include
# as not found instead.  addLineDirective() does the same with a `line file
# name (an octal escape puts any byte there); keep its line mapping under the
# file's own name.
# ──────────────────────────────────────────────────────────────────────────────
file(READ "${slang_SOURCE_DIR}/source/text/SourceManager.cpp" _sm_source)
string(FIND "${_sm_source}" "lazyverilog patch: unconvertible include" _rh_done)
if(_rh_done EQUAL -1)
    set(_rh_old "    fs::path p = path;\n    if (p.is_absolute())")
    set(_ld_old "    fs::path linePath = name;\n")
    string(FIND "${_sm_source}" "${_rh_old}" _rh_at)
    string(FIND "${_sm_source}" "${_ld_old}" _ld_at)
    if(_rh_at EQUAL -1 OR _ld_at EQUAL -1)
        message(FATAL_ERROR "Could not patch slang's SourceManager path conversions; re-derive the patch.")
    endif()
    string(REPLACE "${_rh_old}"
           "    // lazyverilog patch: unconvertible include name is not found, not a throw.\n    fs::path p;\n    try {\n        p = path;\n    }\n    catch (const std::exception&) {\n        return nonstd::make_unexpected(make_error_code(std::errc::illegal_byte_sequence));\n    }\n    if (p.is_absolute())"
           _sm_source "${_sm_source}")
    string(REPLACE "${_ld_old}"
           "    // lazyverilog patch: an unconvertible `line name keeps the file's own, not a throw.\n    fs::path linePath;\n    try {\n        linePath = name;\n    }\n    catch (const std::exception&) {\n        info->lineDirectives.emplace_back(std::string(info->data->name),\n                                          getRawLineNumber(fileLocation, lock), lineNum, level);\n        return;\n    }\n"
           _sm_source "${_sm_source}")
    file(WRITE "${slang_SOURCE_DIR}/source/text/SourceManager.cpp" "${_sm_source}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# External: LspCpp (LSP JSON-RPC transport + type system)
# ──────────────────────────────────────────────────────────────────────────────
FetchContent_Declare(
    LspCpp
    GIT_REPOSITORY https://github.com/kuafuwang/LspCpp.git
    GIT_TAG        82b3d75
    GIT_SUBMODULES "third_party/asio;third_party/ixwebsocket"
)
FetchContent_MakeAvailable(LspCpp)

# LspCpp vendors network-uri and enables -Werror inside that third-party
# project.  GCC's optimized Release builds can emit a false-positive
# -Wmaybe-uninitialized warning in network::detail::uri_part::empty() after
# inlining optional<uri_part> code.  Because the warning originates in vendored
# code, keep LazyVerilog warnings strict but prevent this dependency from
# turning that diagnostic into a release-build failure.  Place this after
# FetchContent_MakeAvailable(LspCpp) so the vendored target already exists.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND TARGET network-uri)
    target_compile_options(network-uri PRIVATE -Wno-error=maybe-uninitialized)
endif()

# Fix: LspCpp includes asio from third_party/asio/asio/{include,src}, which are
# git symlinks to ../include and ../src.  A Windows checkout without symlink
# support writes them as small text files, so no asio header is found.  Swap
# each such stub for a copy of its target.  Headers are only read at build
# time, so doing this after FetchContent_MakeAvailable is early enough.
foreach(_asio_dir include src)
    set(_asio_link "${lspcpp_SOURCE_DIR}/third_party/asio/asio/${_asio_dir}")
    if(EXISTS "${_asio_link}" AND NOT IS_DIRECTORY "${_asio_link}")
        file(REMOVE "${_asio_link}")
        file(COPY "${lspcpp_SOURCE_DIR}/third_party/asio/${_asio_dir}"
             DESTINATION "${lspcpp_SOURCE_DIR}/third_party/asio/asio")
    endif()
endforeach()

# Patch (MinGW only): LspCpp guards two MSVC-only assumptions with _WIN32.
# language.h includes <ppltasks.h> (MSVC's Concurrency runtime, which MinGW
# does not ship), and string_ref.h skips <cstring> on Windows -- MSVC's
# <string> pulls it in, libstdc++'s does not, so _stricmp and ::strlen go
# undeclared.  Narrow both guards to _MSC_VER.  Idempotent, like the patches
# below.
if(MINGW)
    foreach(_msvc_file include/LibLsp/lsp/language/language.h
                       include/LibLsp/lsp/Markup/string_ref.h)
        set(_msvc_path "${lspcpp_SOURCE_DIR}/${_msvc_file}")
        file(READ "${_msvc_path}" _msvc_old)
        # Both files are CRLF upstream; match either line ending.
        string(REGEX REPLACE "#ifdef _WIN32(\r?\n#include <ppltasks.h>)" "#ifdef _MSC_VER\\1"
               _msvc_content "${_msvc_old}")
        string(REGEX REPLACE "#ifndef _WIN32(\r?\n#include <cstring>)" "#ifndef _MSC_VER\\1"
               _msvc_content "${_msvc_content}")
        if(NOT _msvc_content STREQUAL _msvc_old)
            file(WRITE "${_msvc_path}" "${_msvc_content}")
        endif()
        string(FIND "${_msvc_content}" "_MSC_VER\r\n#include" _msvc_crlf)
        string(FIND "${_msvc_content}" "_MSC_VER\n#include" _msvc_lf)
        if(_msvc_crlf EQUAL -1 AND _msvc_lf EQUAL -1)
            message(FATAL_ERROR
                "Could not patch LspCpp's ${_msvc_file} for MinGW. The pinned LspCpp revision "
                "has probably moved and the anchor above no longer matches its source. "
                "Re-derive it before bumping GIT_TAG.")
        endif()
    endforeach()
endif()

# Patch: LspCpp's vendored network/uri/uri.hpp calls std::strtoul without including
# <cstdlib>.  Other standard libraries pull it in through the headers it does include;
# the libc++ of llvm-mingw does not, so the build stops there.  Idempotent.
set(_uri_h "${lspcpp_SOURCE_DIR}/third_party/uri/include/network/uri/uri.hpp")
file(READ "${_uri_h}" _uri_content)
string(FIND "${_uri_content}" "#include <cstdlib>" _uri_done)
if(_uri_done EQUAL -1)
    string(REPLACE "#include <iterator>" "#include <cstdlib>\n#include <iterator>" _uri_content "${_uri_content}")
    string(FIND "${_uri_content}" "#include <cstdlib>" _uri_ok)
    if(_uri_ok EQUAL -1)
        message(FATAL_ERROR
            "Could not add <cstdlib> to LspCpp's network/uri/uri.hpp. The pinned LspCpp revision has "
            "probably moved. Re-derive the anchor above before bumping GIT_TAG.")
    endif()
    file(WRITE "${_uri_h}" "${_uri_content}")
endif()

# Patch: LspCpp's lsServerCapabilities MAKE_REFLECT_STRUCT omits inlayHintProvider,
# so the field is never serialized in the initialize response and clients never see
# the capability. Apply an idempotent string replacement after every cmake run.
set(_caps_h "${lspcpp_SOURCE_DIR}/include/LibLsp/lsp/general/lsServerCapabilities.h")
file(READ "${_caps_h}" _caps_content)
string(REPLACE
    "monikerProvider, semanticTokensProvider\n)"
    "monikerProvider, semanticTokensProvider, inlayHintProvider\n)"
    _caps_content "${_caps_content}")

# Patch: and the same for `positionEncoding` (LSP 3.17).  Without it the server
# has no field to answer the client's `general.positionEncodings` offer in, so
# every session falls back to the protocol's UTF-16 default and pays a
# conversion on both sides of every position.  Guarded on the field's own name
# so a re-configure does not add it twice.
string(FIND "${_caps_content}" "positionEncoding" _caps_encoding_done)
if(_caps_encoding_done EQUAL -1)
    string(REPLACE
        "    optional<lsp::Any> experimental;"
        "    // The position encoding the server selected from the client's offer.\n    // \"utf-8\" | \"utf-16\" | \"utf-32\"; absent means the 3.17 default, UTF-16.\n    optional<std::string> positionEncoding;\n\n    optional<lsp::Any> experimental;"
        _caps_content "${_caps_content}")
    string(REPLACE
        "monikerProvider, semanticTokensProvider, inlayHintProvider\n)"
        "monikerProvider, semanticTokensProvider, inlayHintProvider, positionEncoding\n)"
        _caps_content "${_caps_content}")
endif()
file(WRITE "${_caps_h}" "${_caps_content}")

# An upstream bump that moves either anchor must fail the configure rather than
# produce a server that silently stopped negotiating and started answering
# UTF-8 columns to a client counting UTF-16.
string(FIND "${_caps_content}" "optional<std::string> positionEncoding;" _caps_field_ok)
string(FIND "${_caps_content}" "inlayHintProvider, positionEncoding" _caps_reflect_ok)
if(_caps_field_ok EQUAL -1 OR _caps_reflect_ok EQUAL -1)
    message(FATAL_ERROR
        "Could not patch LspCpp's lsServerCapabilities with the positionEncoding field. The "
        "pinned LspCpp revision has probably moved and the anchors above no longer match its "
        "source. Re-derive them before bumping GIT_TAG.")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: give LspCpp's InitializeResult the `serverInfo` field.
#
# LSP 3.15 added it; LspCpp's declaration predates it and carries `capabilities`
# alone, so there was no field for this server to fill in and clients that show
# the server's version had nothing to show.  Neovim's `:LspInfo` is the case
# that surfaces it -- it reads `client.server_info.version` and prints
# "? (no serverInfo.version response)" when the reply omits it.
#
# Idempotent after populate for the same reason as the patches around it:
# FetchContent's PATCH_COMMAND runs only on the first populate, and a dependency
# that silently loses its patch on a re-configure is worse than one that never
# had it.  The replacement text is in cmake/lspcpp/ so it reads as C++ rather
# than as an escaped CMake string.
# ──────────────────────────────────────────────────────────────────────────────
set(_init_h "${lspcpp_SOURCE_DIR}/include/LibLsp/lsp/general/initialize.h")
set(_init_anchor
"/**
 * The capabilities the language server provides.
 */
struct InitializeResult
{
    lsServerCapabilities capabilities;
    MAKE_SWAP_METHOD(InitializeResult, capabilities);
};

MAKE_REFLECT_STRUCT(InitializeResult, capabilities);")

file(READ "${_init_h}" _init_content)
string(FIND "${_init_content}" "serverInfo" _init_done)
if(_init_done EQUAL -1)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lspcpp/initialize_server_info.h.in" _init_insert)
    string(STRIP "${_init_insert}" _init_insert)
    string(REPLACE "${_init_anchor}" "${_init_insert}" _init_content "${_init_content}")
    file(WRITE "${_init_h}" "${_init_content}")
endif()

# An upstream bump that moves the anchor must fail the configure, not produce a
# server that has quietly stopped identifying itself.
string(FIND "${_init_content}" "serverInfo" _init_ok)
if(_init_ok EQUAL -1)
    message(FATAL_ERROR
        "Could not patch LspCpp's InitializeResult with the serverInfo field. The pinned "
        "LspCpp revision has probably moved and the anchor above no longer matches its "
        "source. Re-derive it before bumping GIT_TAG.")
endif()

# EditWatermark parses the raw didChange messages LspCpp hands it through the
# hook below, and parses them with the same JSON library LspCpp itself uses so
# the two agree on what a message says.  LspCpp keeps RapidJSON a private
# include, so name it here; this is the vendored copy its own configure reports
# as "Using local RapidJSON".
set(LAZYVERILOG_RAPIDJSON_INCLUDE "${lspcpp_SOURCE_DIR}/third_party/rapidjson/include")
if(NOT EXISTS "${LAZYVERILOG_RAPIDJSON_INCLUDE}/rapidjson/document.h")
    message(FATAL_ERROR
        "RapidJSON headers not found at ${LAZYVERILOG_RAPIDJSON_INCLUDE}. LspCpp vendors them "
        "as a submodule; src/edit_watermark.cpp needs them to read incoming messages.")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: give LspCpp's RemoteEndPoint a reader-thread hook for incoming messages.
#
# LspCpp reads framed messages on one thread and asio::post()s each of them to a
# thread pool; with one thread in it that pool runs them strictly in order.  So a
# handler only ever sees messages that have already been dispatched, and cannot
# tell that a newer edit to the same document is already in flight — the pending
# work is in asio's own task queue, which has no introspection API, and each
# entry is an unparsed string besides.  The producer callback, which fires once
# per complete framed message before that post, is the one place where it is
# visible.  The hook itself takes no position on what a message means; see
# EditWatermark in src/edit_watermark.hpp for what this server does with it.
#
# Applied as an idempotent edit after populate, for the same reason as the patch
# above: FetchContent's PATCH_COMMAND runs only on the first populate, and a
# dependency that silently loses its patch on a re-configure is worse than one
# that never had it.  The inserted text is in cmake/lspcpp/ so it reads as C++
# rather than as an escaped CMake string.
# ──────────────────────────────────────────────────────────────────────────────
set(_rep_h "${lspcpp_SOURCE_DIR}/include/LibLsp/JsonRpc/RemoteEndPoint.h")
set(_rep_cpp "${lspcpp_SOURCE_DIR}/src/jsonrpc/RemoteEndPoint.cpp")
set(_rep_h_anchor "    void handle(MessageIssue&&) override;")
set(_rep_cpp_anchor "                    asio::post(")

file(READ "${_rep_h}" _rep_h_content)
string(FIND "${_rep_h_content}" "setIncomingMessagePreview" _rep_h_done)
if(_rep_h_done EQUAL -1)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lspcpp/remote_endpoint_preview.h.in" _rep_h_insert)
    string(REPLACE "${_rep_h_anchor}" "${_rep_h_anchor}\n${_rep_h_insert}"
           _rep_h_content "${_rep_h_content}")
    file(WRITE "${_rep_h}" "${_rep_h_content}")
endif()

file(READ "${_rep_cpp}" _rep_cpp_content)
string(FIND "${_rep_cpp_content}" "incoming_message_preview_" _rep_cpp_done)
if(_rep_cpp_done EQUAL -1)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lspcpp/remote_endpoint_preview.cpp.in" _rep_cpp_insert)
    string(REPLACE "${_rep_cpp_anchor}" "${_rep_cpp_insert}${_rep_cpp_anchor}"
           _rep_cpp_content "${_rep_cpp_content}")
    file(WRITE "${_rep_cpp}" "${_rep_cpp_content}")
endif()

# An upstream bump that moves either anchor must fail the configure, not produce
# a server that has quietly stopped dropping superseded work.
string(FIND "${_rep_h_content}" "setIncomingMessagePreview" _rep_h_ok)
string(FIND "${_rep_cpp_content}" "incoming_message_preview_" _rep_cpp_ok)
if(_rep_h_ok EQUAL -1 OR _rep_cpp_ok EQUAL -1)
    message(FATAL_ERROR
        "Could not patch LspCpp's RemoteEndPoint with the incoming-message preview hook. "
        "The pinned LspCpp revision has probably moved and the anchors above no longer "
        "match its source. Re-derive them before bumping GIT_TAG.")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: answer a request for a method nobody handles with MethodNotFound.
#
# LspCpp logs "Unknown support request" (no parser for the method) or "can't
# find method2request" (a parser but no handler) and drops the message, so a
# client that sends e.g. textDocument/declaration waits for its own timeout (30 s
# in Neovim).  JSON-RPC requires a reply to every request; unknown notifications
# stay ignored.  Idempotent; the helper is in cmake/lspcpp/.
# ──────────────────────────────────────────────────────────────────────────────
set(_unk_inc_anchor "#include \"LibLsp/JsonRpc/RemoteEndPoint.h\"")
set(_unk_fn_anchor "bool RemoteEndPoint::dispatch(std::string const& content)")
set(_unk_parse_anchor "                std::string info = \"Unknown support request message when consumer message:\\n\";")
set(_unk_handler_anchor "        local_endpoint->onRequest(std::move(msg));")
file(READ "${_rep_cpp}" _unk_content)
string(FIND "${_unk_content}" "lazyverilogMethodNotFound" _unk_done)
if(_unk_done EQUAL -1)
    foreach(_unk_anchor _unk_inc_anchor _unk_fn_anchor _unk_parse_anchor _unk_handler_anchor)
        string(FIND "${_unk_content}" "${${_unk_anchor}}" _unk_at)
        if(_unk_at EQUAL -1)
            message(FATAL_ERROR
                "Could not patch LspCpp's RemoteEndPoint to answer unknown requests (${_unk_anchor}). "
                "The pinned LspCpp revision has probably moved and the anchor no longer matches its "
                "source. Re-derive it before bumping GIT_TAG.")
        endif()
    endforeach()
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lspcpp/unknown_request_method_not_found.cpp.in" _unk_insert)
    string(REPLACE "${_unk_inc_anchor}" "${_unk_inc_anchor}\n#include \"LibLsp/lsp/lsp_diagnostic.h\""
           _unk_content "${_unk_content}")
    string(REPLACE "${_unk_fn_anchor}" "${_unk_insert}${_unk_fn_anchor}" _unk_content "${_unk_content}")
    # No parser for the method: dispatch() gets no message at all.
    string(REPLACE "${_unk_parse_anchor}"
           "                lsRequestId unknown_id;\n                ReflectMember(visitor, \"id\", unknown_id);\n                lazyverilogMethodNotFound(*this, unknown_id, visitor[\"method\"]->GetString());\n${_unk_parse_anchor}"
           _unk_content "${_unk_content}")
    # A parser but no handler: GenericEndpoint::onRequest() returns false.
    # Every registered handler returns true.
    string(REPLACE "${_unk_handler_anchor}"
           "        auto const unknown_id = req->id;\n        std::string const unknown_method = req->GetMethodType();\n        if (!local_endpoint->onRequest(std::move(msg)))\n            lazyverilogMethodNotFound(*this, unknown_id, unknown_method);"
           _unk_content "${_unk_content}")
    file(WRITE "${_rep_cpp}" "${_unk_content}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: every message that is written is UTF-8.  A source file can have another
# encoding (a Korean comment in EUC-KR), and what quotes it, a hover or a
# diagnostic, would make the client drop the whole message.  Here, where all of
# them pass, so that no feature has to think of it.  Idempotent.
# ──────────────────────────────────────────────────────────────────────────────
set(_utf8_anchor "    auto const& s = msg.ToJson();\n")
file(READ "${_rep_cpp}" _utf8_cpp)
string(FIND "${_utf8_cpp}" "valid_utf8" _utf8_done)
if(_utf8_done EQUAL -1)
    string(FIND "${_utf8_cpp}" "${_utf8_anchor}" _utf8_at)
    if(_utf8_at EQUAL -1)
        message(FATAL_ERROR "Could not patch LspCpp's WriterMsg() to write UTF-8; re-derive the patch.")
    endif()
    string(REPLACE "${_utf8_anchor}" "    auto const s = valid_utf8(msg.ToJson()); // LazyVerilog patch\n"
           _utf8_cpp "${_utf8_cpp}")
    file(WRITE "${_rep_cpp}" "#include \"utf8.hpp\" // LazyVerilog patch\n${_utf8_cpp}")
endif()
set_property(SOURCE "${_rep_cpp}" TARGET_DIRECTORY lspcpp APPEND PROPERTY
             INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/src")

# ──────────────────────────────────────────────────────────────────────────────
# Patch: the end of the input, and a response that cannot be read.
#
# When the input ends (an editor that crashed sends no `exit`), LspCpp's reader
# thread returns and tells nobody, so the server stayed for good.  And a response
# whose result does not have the expected shape was logged and dropped, so its
# future was never set.  Idempotent; the inserted text is in cmake/lspcpp/.
# ──────────────────────────────────────────────────────────────────────────────
set(_end_reader_anchor "        [&]()\n        {\n            d_ptr->message_producer->listen(")
set(_end_stop_anchor "            );\n        }\n    );\n}\n\nvoid RemoteEndPoint::stop()")
set(_end_parse_anchor "jsonHandler->parseResponseMessage(msgInfo->method, visitor)")
file(READ "${_rep_cpp}" _end_cpp)
file(READ "${_rep_h}" _end_h)
string(FIND "${_end_cpp}" "input_ended" _end_done)
if(_end_done EQUAL -1)
    foreach(_end_anchor _end_reader_anchor _end_stop_anchor _end_parse_anchor _unk_fn_anchor)
        string(FIND "${_end_cpp}" "${${_end_anchor}}" _end_at)
        if(_end_at EQUAL -1)
            message(FATAL_ERROR
                "Could not patch LspCpp's RemoteEndPoint for the end of the input (${_end_anchor}). "
                "The pinned LspCpp revision has probably moved and the anchor no longer matches its "
                "source. Re-derive it before bumping GIT_TAG.")
        endif()
    endforeach()
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lspcpp/remote_endpoint_input_end.h.in" _end_h_insert)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lspcpp/remote_endpoint_input_end.cpp.in" _end_cpp_insert)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lspcpp/unreadable_response.cpp.in" _end_parse_insert)
    string(REPLACE "${_rep_h_anchor}" "${_rep_h_anchor}\n${_end_h_insert}" _end_h "${_end_h}")
    string(REPLACE "${_end_parse_anchor}"
           "lazyverilogParseResponse(*jsonHandler, msgInfo->method, visitor, id)" _end_cpp "${_end_cpp}")
    string(REPLACE "${_unk_fn_anchor}" "${_end_parse_insert}${_unk_fn_anchor}" _end_cpp "${_end_cpp}")
    # `input_ended` is the reader's own copy: the endpoint may be gone by then.
    string(REPLACE "${_end_reader_anchor}"
           "        [this, input_ended = input_ended_]()\n        {\n            d_ptr->message_producer->listen("
           _end_cpp "${_end_cpp}")
    string(REPLACE "${_end_stop_anchor}"
           "            );\n            if (input_ended)\n            {\n                input_ended();\n            }\n        }\n    );\n}\n\n${_end_cpp_insert}void RemoteEndPoint::stop()"
           _end_cpp "${_end_cpp}")
    file(WRITE "${_rep_h}" "${_end_h}")
    file(WRITE "${_rep_cpp}" "${_end_cpp}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: the server supplies the thread that handles messages.
#
# LspCpp's pool makes its own threads, with the stack the platform gives, and a
# handler reads syntax trees; see src/thread.hpp.  A RemoteEndPoint with no
# workers makes none, and the server's own thread joins the pool here.
# Idempotent; the inserted text is in cmake/lspcpp/.
# ──────────────────────────────────────────────────────────────────────────────
set(_hand_cpp_anchor "void RemoteEndPoint::stop()")
file(READ "${_rep_h}" _hand_h)
file(READ "${_rep_cpp}" _hand_cpp)
string(FIND "${_hand_h}" "handleMessages" _hand_done)
if(_hand_done EQUAL -1)
    string(FIND "${_hand_h}" "${_rep_h_anchor}" _hand_h_at)
    string(FIND "${_hand_cpp}" "${_hand_cpp_anchor}" _hand_cpp_at)
    if(_hand_h_at EQUAL -1 OR _hand_cpp_at EQUAL -1)
        message(FATAL_ERROR
            "Could not patch LspCpp's RemoteEndPoint to handle messages on the server's thread. "
            "The pinned LspCpp revision has probably moved and the anchors no longer match its "
            "source. Re-derive them before bumping GIT_TAG.")
    endif()
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lspcpp/remote_endpoint_handle.h.in" _hand_h_insert)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lspcpp/remote_endpoint_handle.cpp.in" _hand_cpp_insert)
    string(REPLACE "${_rep_h_anchor}" "${_rep_h_anchor}\n${_hand_h_insert}" _hand_h "${_hand_h}")
    string(REPLACE "${_hand_cpp_anchor}" "${_hand_cpp_insert}${_hand_cpp_anchor}" _hand_cpp "${_hand_cpp}")
    file(WRITE "${_rep_h}" "${_hand_h}")
    file(WRITE "${_rep_cpp}" "${_hand_cpp}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: a value that should be an object and is not is an error.
#
# LspCpp's JsonReader looked for members in whatever value was there, so a
# `"params": 5` or a `"result": 5` crashed the server.  It throws now, as for a
# value of any other wrong type.  `null` and `[]` have no members: clients send
# them for what they leave out, `[]` for an empty Lua table.  Idempotent.
# ──────────────────────────────────────────────────────────────────────────────
set(_obj_cpp "${lspcpp_SOURCE_DIR}/src/jsonrpc/serializer.cpp")
set(_obj_map_anchor "void JsonReader::IterMap(std::function<void(char const*, Reader&)> fn)\n{\n")
set(_obj_member_anchor
    "void JsonReader::DoMember(char const* name, std::function<void(Reader&)> fn)\n{\n")
set(_obj_check
    "    // LazyVerilog patch: not an object\n    if (m_->IsNull() || (m_->IsArray() && m_->Empty()))\n    {\n        return;\n    }\n    if (!m_->IsObject())\n    {\n        throw std::invalid_argument(\"object\");\n    }\n")
file(READ "${_obj_cpp}" _obj_content)
string(FIND "${_obj_content}" "LazyVerilog patch: not an object" _obj_done)
if(_obj_done EQUAL -1)
    string(FIND "${_obj_content}" "${_obj_map_anchor}" _obj_map_at)
    string(FIND "${_obj_content}" "${_obj_member_anchor}" _obj_member_at)
    if(_obj_map_at EQUAL -1 OR _obj_member_at EQUAL -1)
        message(FATAL_ERROR
            "Could not patch LspCpp's JsonReader for values that are no objects. The pinned LspCpp "
            "revision has probably moved and the anchors no longer match its source. Re-derive "
            "them before bumping GIT_TAG.")
    endif()
    string(REPLACE "${_obj_map_anchor}" "${_obj_map_anchor}${_obj_check}" _obj_content "${_obj_content}")
    string(REPLACE "${_obj_member_anchor}" "${_obj_member_anchor}${_obj_check}" _obj_content "${_obj_content}")
    file(WRITE "${_obj_cpp}" "${_obj_content}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Patch: LspCpp's per-thread Context must not be a thread_local with a destructor.
#
# MinGW's emulated TLS frees a thread's storage before it runs that thread's
# thread_local destructors, so the destructor runs on freed memory.  The
# dispatch thread exits when the server shuts down, and its Context -- a
# shared_ptr -- turned every such exit into heap corruption (0xC0000374).  The
# server's own caches avoid thread_local for the same reason.  Idempotent, like
# the patches above; the replacement is in cmake/lspcpp/.
# ──────────────────────────────────────────────────────────────────────────────
set(_ctx_cpp "${lspcpp_SOURCE_DIR}/src/jsonrpc/Context.cpp")
set(_ctx_anchor "    static thread_local auto c = Context::empty();\n    return c;\n")
file(READ "${_ctx_cpp}" _ctx_content)
string(FIND "${_ctx_content}" "LazyVerilog patch: no thread_local destructor" _ctx_done)
if(_ctx_done EQUAL -1)
    string(FIND "${_ctx_content}" "${_ctx_anchor}" _ctx_at)
    if(_ctx_at EQUAL -1)
        message(FATAL_ERROR
            "Could not patch LspCpp's Context::current() thread_local. The pinned LspCpp "
            "revision has probably moved and the anchor above no longer matches its source. "
            "Re-derive it before bumping GIT_TAG.")
    endif()
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lspcpp/current_context.cpp.in" _ctx_insert)
    string(REPLACE "${_ctx_anchor}" "${_ctx_insert}" _ctx_content "${_ctx_content}")
    file(WRITE "${_ctx_cpp}" "${_ctx_content}")
endif()

# ──────────────────────────────────────────────────────────────────────────────
# Version string for --version, from the nearest git tag
# ──────────────────────────────────────────────────────────────────────────────
execute_process(
    COMMAND git describe --tags --always --dirty
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE LAZYVERILOG_GIT_VERSION
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE _git_describe_result
    ERROR_QUIET
)
if(NOT _git_describe_result EQUAL 0 OR LAZYVERILOG_GIT_VERSION STREQUAL "")
    set(LAZYVERILOG_GIT_VERSION "unknown")
endif()
add_compile_definitions(LAZYVERILOG_VERSION="${LAZYVERILOG_GIT_VERSION}")

# ----------------------------------------------------------------------------
# Startup banner: embed assets/ascii_logo.txt as a generated header
#
# The art has to travel inside every binary -- a released lazyverilog-lint is
# a single downloaded file with no assets/ directory beside it -- so it is
# baked in at configure time rather than read from disk at runtime.
#
# configure_file() is deliberately NOT used: it substitutes @VAR@ and expands
# an undefined VAR to nothing, and the logo is a solid field of @ characters.
# The header is assembled here and emitted with file(GENERATE), which performs
# no substitution and rewrites only when the content actually changed, so an
# unchanged logo does not force a rebuild on every cmake run.
# ----------------------------------------------------------------------------
set(LAZYVERILOG_LOGO_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/assets/ascii_logo.txt)
set(LAZYVERILOG_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${LAZYVERILOG_LOGO_SOURCE})
file(READ ${LAZYVERILOG_LOGO_SOURCE} LAZYVERILOG_LOGO_TEXT)
# Normalize line endings here rather than relying on the compiler folding them
# inside the raw string: the asset is stored LF and checked out CRLF on Windows,
# and the embedded bytes should not depend on which side built the binary.
string(REPLACE "\r\n" "\n" LAZYVERILOG_LOGO_TEXT "${LAZYVERILOG_LOGO_TEXT}")
string(REPLACE "\r" "\n" LAZYVERILOG_LOGO_TEXT "${LAZYVERILOG_LOGO_TEXT}")
file(GENERATE
    OUTPUT ${LAZYVERILOG_GENERATED_DIR}/lazyverilog_ascii_logo.hpp
    CONTENT "#pragma once
// Generated by CMake from assets/ascii_logo.txt -- do not edit by hand.
inline constexpr const char* kLazyVerilogAsciiLogo =
    R\"LVLOGO(${LAZYVERILOG_LOGO_TEXT})LVLOGO\";
")
include_directories(${LAZYVERILOG_GENERATED_DIR})

# ──────────────────────────────────────────────────────────────────────────────
# Main LSP server binary
# ──────────────────────────────────────────────────────────────────────────────
# Everything but the server's own two files, compiled once and linked into the
# server, the tests and the CLI tools.  A static library, so each binary takes
# only the objects it references.
add_library(lazyverilog-core STATIC
    src/banner.cpp
    src/client_watch.cpp
    src/config.cpp
    src/cpu_budget.cpp
    src/user_pattern.cpp
    src/filelist.cpp
    src/analyzer.cpp
    src/dynamic_file_index.cpp
    src/background_compiler.cpp
    src/background_indexer.cpp
    src/syntax_index.cpp
    src/syntax_index_shared.cpp
    src/name_graph.cpp
    src/name_resolver.cpp
    src/unread_names.cpp
    src/find_references.cpp
    src/callees.cpp
    src/definition.cpp
    src/design_units.cpp
    src/members.cpp
    src/port_order.cpp
    src/port_type.cpp
    src/declaration_text.cpp
    src/module_facts.cpp
    src/index_cache.cpp
    src/include_search.cpp
    src/index_cache_writer.cpp
    src/shard_store.cpp
    src/thread.cpp
    src/open_documents.cpp
    src/project_root.cpp
    src/implicit_project.cpp
    src/parse_inputs.cpp
    src/fix_apply.cpp
    src/features/fix_slang.cpp
    src/edit_watermark.cpp
    src/position_encoding.cpp
    src/features/hover.cpp
    src/features/definition.cpp
    src/features/references.cpp
    src/features/document_highlight.cpp
    src/features/selection_range.cpp
    src/features/rename.cpp
    src/features/completion.cpp
    src/features/signature_help.cpp
    src/features/inlay_hints.cpp
    src/features/argument_hints.cpp
    src/features/workspace_symbols.cpp
    src/features/document_symbols.cpp
    src/features/formatter.cpp
    src/features/lint.cpp
    src/features/lint_codes.cpp
    src/features/autoinst.cpp
    src/features/autoinst_positional.cpp
    src/features/syntax_edit.cpp
    src/features/instance_edit.cpp
    src/features/diagram.cpp
    src/features/diagram_model.cpp
    src/features/rtl_tree.cpp
    src/features/diagram_render.cpp
    src/features/autoarg.cpp
    src/features/autowire.cpp
    src/features/autoff.cpp
    src/features/autofunc.cpp
    src/features/connect.cpp
    src/features/code_action.cpp
    src/features/macro_role.cpp
    src/features/folding_range.cpp
)
if(MSVC)
    # analyzer.cpp has more sections than the default object format can number.
    target_compile_options(lazyverilog-core PRIVATE /bigobj)
endif()
target_include_directories(lazyverilog-core PUBLIC
    src
    ${lspcpp_SOURCE_DIR}/include
    ${LAZYVERILOG_RAPIDJSON_INCLUDE}
)
target_link_libraries(lazyverilog-core
    PUBLIC
        slang::slang
        lspcpp
        tomlplusplus::tomlplusplus
    PRIVATE
        Boost::headers
)

add_executable(lazyverilog-lsp src/main.cpp src/server.cpp)
target_link_libraries(lazyverilog-lsp PRIVATE lazyverilog-core)

# ──────────────────────────────────────────────────────────────────────────────
# Test binary (Catch2)
# ──────────────────────────────────────────────────────────────────────────────
enable_testing()

set(LAZYVERILOG_TEST_SOURCES
    tests/test_main.cpp
    tests/test_scaling.cpp
    tests/test_config.cpp
    tests/test_cpu_budget.cpp
    tests/test_path_uri.cpp
    tests/test_json_string.cpp
    tests/test_quiet_text.cpp
    tests/test_fix_apply.cpp
    tests/test_lint_fix.cpp
    tests/test_filelist.cpp
    tests/test_document_sync.cpp
    tests/test_lsp_position_encoding.cpp
    tests/test_open_parse_header_cache.cpp
    tests/test_open_header_projection.cpp
    tests/test_open_shard_scope.cpp
    tests/test_syntax_index.cpp
    tests/test_shared_header_scaling.cpp
    tests/test_index_cache.cpp
    tests/test_index_cache_writer.cpp
    tests/test_project_root.cpp
    tests/test_implicit_project.cpp
    tests/test_cancelled_requests.cpp
    tests/test_edit_watermark.cpp
    tests/test_request_pool.cpp
    tests/test_formatter.cpp
    tests/test_formatter_regressions.cpp
    tests/test_formatter_invariants.cpp
    tests/test_formatter_branches.cpp
    tests/test_formatter_annotator.cpp
    tests/test_formatter_items.cpp
    tests/test_formatter_align.cpp
    tests/test_formatter_line_breaker.cpp
    tests/test_formatter_cst_oracle.cpp
    tests/test_formatter_align_oracle.cpp
    tests/test_formatter_syntax_coverage.cpp
    tests/test_user_pattern.cpp
    tests/test_lint.cpp
    tests/test_lint_codes.cpp
    tests/test_autoff.cpp
    tests/test_connect.cpp
    tests/test_references.cpp
    tests/test_document_highlight.cpp
    tests/test_selection_range.cpp
    tests/test_rename.cpp
    tests/test_name_resolution.cpp
    tests/test_source_guards.cpp
    tests/test_thread.cpp
    tests/test_rename_complete.cpp
    tests/test_declaration_text.cpp
    tests/test_definition.cpp
    tests/test_inlay_hints.cpp
    tests/test_lsp_features.cpp
    tests/test_macro_role.cpp
    tests/test_signature_help.cpp
    tests/test_argument_hints.cpp
    tests/test_autoinst_positional.cpp
    tests/test_diagram.cpp
    tests/test_module_facts.cpp
    tests/test_completion.cpp
    tests/test_folding_ranges.cpp
    tests/test_document_symbols.cpp
    tests/test_invariants.cpp
    tests/test_opentitan_benchmark.cpp
)

add_executable(lazyverilog-tests ${LAZYVERILOG_TEST_SOURCES})
target_compile_definitions(lazyverilog-tests PRIVATE LAZYVERILOG_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_include_directories(lazyverilog-tests PRIVATE tests)
if(MSVC)
    # test_formatter_regressions.cpp has too many test cases for the default one.
    target_compile_options(lazyverilog-tests PRIVATE /bigobj)
endif()
target_link_libraries(lazyverilog-tests PRIVATE lazyverilog-core Catch2::Catch2WithMain)

# -DLAZYVERILOG_COVERAGE=ON: line and branch coverage of our own code (the
# core library and the tests that include its headers), not of dependencies.
# GCC writes .gcda files for gcovr; Clang writes a .profraw for llvm-cov.
# Used by the nightly formatter corpus job (docs/dev/formatter-contracts.md).
option(LAZYVERILOG_COVERAGE "Instrument lazyverilog-core and lazyverilog-tests for coverage" OFF)
if(LAZYVERILOG_COVERAGE)
    if(MSVC)
        message(FATAL_ERROR "LAZYVERILOG_COVERAGE needs GCC or Clang")
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        set(LAZYVERILOG_COVERAGE_FLAGS -fprofile-instr-generate -fcoverage-mapping)
    else()
        set(LAZYVERILOG_COVERAGE_FLAGS --coverage)
    endif()
    target_compile_options(lazyverilog-core PRIVATE ${LAZYVERILOG_COVERAGE_FLAGS})
    target_compile_options(lazyverilog-tests PRIVATE ${LAZYVERILOG_COVERAGE_FLAGS})
    # Every executable linking the instrumented core needs the profile runtime.
    target_link_options(lazyverilog-core INTERFACE ${LAZYVERILOG_COVERAGE_FLAGS})
endif()

include(Catch)
catch_discover_tests(lazyverilog-tests)

add_executable(parse-bench tools/parse_bench.cpp)
target_link_libraries(parse-bench PRIVATE lazyverilog-core)

add_executable(index-bench tools/index_bench.cpp)
target_link_libraries(index-bench PRIVATE lazyverilog-core)

add_executable(lazyverilog-fmt tools/fmt_file.cpp)
target_link_libraries(lazyverilog-fmt PRIVATE lazyverilog-core)

# The project bootstrap the lint and rtltree CLIs share.
add_executable(lazyverilog-lint tools/lint_file.cpp tools/cli_project.cpp)
target_include_directories(lazyverilog-lint PRIVATE tools)
target_link_libraries(lazyverilog-lint PRIVATE lazyverilog-core)

add_executable(lazyverilog-rtltree tools/rtltree_file.cpp tools/cli_project.cpp)
target_include_directories(lazyverilog-rtltree PRIVATE tools)
target_link_libraries(lazyverilog-rtltree PRIVATE lazyverilog-core)

# Compares the wires `:Diagram` draws with slang's elaboration of the design.
add_executable(lazyverilog-diagram-check tools/diagram_check.cpp tools/cli_project.cpp)
target_include_directories(lazyverilog-diagram-check PRIVATE tools tests)
target_link_libraries(lazyverilog-diagram-check PRIVATE lazyverilog-core)
add_test(
    NAME diagram-check-elements
    COMMAND lazyverilog-diagram-check
            -f ${CMAKE_CURRENT_SOURCE_DIR}/tests/diagram_check/elements.f
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/diagram_check
)

add_executable(lazyverilog-rtl-format-test tests/rtl_format_sweep.cpp)
add_test(
    NAME formatter-rtl-corpus
    COMMAND lazyverilog-rtl-format-test
            $<TARGET_FILE:lazyverilog-fmt>
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/rtl/lazyverilog_formatter_corpus
)

add_executable(lazyverilog-lint-cli-smoke tests/lint_cli_smoke.cpp)
target_include_directories(lazyverilog-lint-cli-smoke PRIVATE tests)
add_test(
    NAME lint-cli-smoke
    COMMAND lazyverilog-lint-cli-smoke
            $<TARGET_FILE:lazyverilog-lint>
            ${CMAKE_CURRENT_SOURCE_DIR}
)

add_executable(lazyverilog-config-root-cli-smoke tests/config_root_cli_smoke.cpp)
target_include_directories(lazyverilog-config-root-cli-smoke PRIVATE tests)
add_test(
    NAME config-root-cli-smoke
    COMMAND lazyverilog-config-root-cli-smoke
            $<TARGET_FILE:lazyverilog-lsp>
            ${CMAKE_CURRENT_SOURCE_DIR}
)

add_executable(lazyverilog-request-reply-cli-smoke tests/request_reply_cli_smoke.cpp)
target_include_directories(lazyverilog-request-reply-cli-smoke PRIVATE tests)
add_test(
    NAME request-reply-cli-smoke
    COMMAND lazyverilog-request-reply-cli-smoke
            $<TARGET_FILE:lazyverilog-lsp>
)
set_tests_properties(request-reply-cli-smoke PROPERTIES TIMEOUT 120)

# Kills a client process; fork() and signals, so not on Windows.
if(UNIX)
    add_executable(lazyverilog-client-death-smoke tests/client_death_smoke.cpp)
    add_test(
        NAME client-death-smoke
        COMMAND lazyverilog-client-death-smoke
                $<TARGET_FILE:lazyverilog-lsp>
    )
    set_tests_properties(client-death-smoke PROPERTIES TIMEOUT 120)
endif()

add_executable(lazyverilog-server-info-cli-smoke tests/server_info_cli_smoke.cpp)
target_include_directories(lazyverilog-server-info-cli-smoke PRIVATE tests)
add_test(
    NAME server-info-cli-smoke
    COMMAND lazyverilog-server-info-cli-smoke
            $<TARGET_FILE:lazyverilog-lsp>
)

add_executable(lazyverilog-banner-cli-smoke tests/banner_cli_smoke.cpp)
target_include_directories(lazyverilog-banner-cli-smoke PRIVATE tests)
add_test(
    NAME banner-cli-smoke
    COMMAND lazyverilog-banner-cli-smoke
            $<TARGET_FILE:lazyverilog-lint>
            $<TARGET_FILE:lazyverilog-fmt>
            ${CMAKE_CURRENT_SOURCE_DIR}
)

add_executable(lazyverilog-rtltree-cli-smoke tests/rtltree_cli_smoke.cpp)
target_include_directories(lazyverilog-rtltree-cli-smoke PRIVATE tests)
add_test(
    NAME rtltree-cli-smoke
    COMMAND lazyverilog-rtltree-cli-smoke
            $<TARGET_FILE:lazyverilog-rtltree>
            ${CMAKE_CURRENT_SOURCE_DIR}
)

# The shipped Neovim plugin against the real server: one client for every
# buffer, and the file watcher.  Skipped (not registered) where nvim is not
# installed.
find_program(LAZYVERILOG_NVIM nvim)
if(LAZYVERILOG_NVIM)
    foreach(smoke client watch autoinst diagram commands)
        add_test(
            NAME nvim-${smoke}-smoke
            COMMAND ${LAZYVERILOG_NVIM} --headless -u NONE -i NONE
                    -c "luafile ${CMAKE_CURRENT_SOURCE_DIR}/tests/nvim_${smoke}_smoke.lua"
        )
        set_tests_properties(nvim-${smoke}-smoke PROPERTIES
            TIMEOUT 60
            ENVIRONMENT "LAZYVERILOG_REPO=${CMAKE_CURRENT_SOURCE_DIR};LAZYVERILOG_LSP=$<TARGET_FILE:lazyverilog-lsp>")
    endforeach()
else()
    message(STATUS "nvim not found: nvim smoke tests not registered")
endif()

# LSP session fuzzer (tools/lsp_fuzz.py, docs/dev/fuzzing.md).  --server is
# split POSIX-style, so the binary path is single-quoted.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    # A sanitized server is several times slower: lazyverilog.lintAll compiles the
    # whole project and outlasts the default 10 s reply timeout under ASan.
    # lintAll also outlasts 10 s on a loaded machine (ctest -j), so commands
    # get their own, longer timeout; a real hang still fails.
    set(LAZYVERILOG_FUZZ_REPLY_TIMEOUT 10)
    set(LAZYVERILOG_FUZZ_COMMAND_TIMEOUT 30)
    set(LAZYVERILOG_FUZZ_SMOKE_TIMEOUT 120)
    if(LAZYVERILOG_SANITIZE)
        set(LAZYVERILOG_FUZZ_REPLY_TIMEOUT 60)
        set(LAZYVERILOG_FUZZ_COMMAND_TIMEOUT 120)
        set(LAZYVERILOG_FUZZ_SMOKE_TIMEOUT 300)
    endif()
    add_test(
        NAME lsp-fuzz-unit
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_lsp_fuzz.py
    )
    add_test(
        NAME lsp-fuzz-smoke
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/lsp_fuzz.py
                --server "'$<TARGET_FILE:lazyverilog-lsp>'"
                --root ${CMAKE_CURRENT_SOURCE_DIR}/tests/rtl/hpc60
                --seed 1 --seconds 60
                --reply-timeout ${LAZYVERILOG_FUZZ_REPLY_TIMEOUT}
                --command-timeout ${LAZYVERILOG_FUZZ_COMMAND_TIMEOUT}
                --out ${CMAKE_CURRENT_BINARY_DIR}/fuzz-smoke
    )
    set_tests_properties(lsp-fuzz-smoke PROPERTIES TIMEOUT ${LAZYVERILOG_FUZZ_SMOKE_TIMEOUT})
    file(GLOB LAZYVERILOG_FUZZ_SESSIONS CONFIGURE_DEPENDS
         ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz_sessions/*.jsonl)
    add_test(
        NAME lsp-fuzz-replay
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/lsp_fuzz.py
                --server "'$<TARGET_FILE:lazyverilog-lsp>'"
                --replay ${LAZYVERILOG_FUZZ_SESSIONS}
                --reply-timeout ${LAZYVERILOG_FUZZ_REPLY_TIMEOUT}
                --command-timeout ${LAZYVERILOG_FUZZ_COMMAND_TIMEOUT}
                --out ${CMAKE_CURRENT_BINARY_DIR}/fuzz-replay
    )
    add_test(
        NAME implicit-project-smoke
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/implicit_project_smoke.py
                --binary $<TARGET_FILE:lazyverilog-lsp>
    )
    set_tests_properties(implicit-project-smoke PROPERTIES TIMEOUT 120)
    add_test(
        NAME rename-smoke
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/rename_smoke.py
                --binary $<TARGET_FILE:lazyverilog-lsp>
    )
    set_tests_properties(rename-smoke PROPERTIES TIMEOUT 120)
    add_test(
        NAME deep-tree-smoke
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/deep_tree_smoke.py
                --binary $<TARGET_FILE:lazyverilog-lsp>
                --lint $<TARGET_FILE:lazyverilog-lint>
    )
    set_tests_properties(deep-tree-smoke PROPERTIES TIMEOUT 240)
    add_test(
        NAME inlay-refresh-smoke
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/inlay_refresh_smoke.py
                --binary $<TARGET_FILE:lazyverilog-lsp>
    )
    set_tests_properties(inlay-refresh-smoke PROPERTIES TIMEOUT 120)
    add_test(
        NAME include-completion-smoke
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/include_completion_smoke.py
                --binary $<TARGET_FILE:lazyverilog-lsp>
    )
    set_tests_properties(include-completion-smoke PROPERTIES TIMEOUT 120)
    add_test(
        NAME signature-help-smoke
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/signature_help_smoke.py
                --binary $<TARGET_FILE:lazyverilog-lsp>
                --fixture ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/signature_help/tb.sv
                --filelist ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/signature_help/lib_pkg.sv
    )
    set_tests_properties(signature-help-smoke PROPERTIES TIMEOUT 180)
    add_test(
        NAME encoding-smoke
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/encoding_smoke.py
                --binary $<TARGET_FILE:lazyverilog-lsp>
    )
    set_tests_properties(encoding-smoke PROPERTIES TIMEOUT 180)
    add_test(
        NAME argument-hints-smoke
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/argument_hints_smoke.py
                --binary $<TARGET_FILE:lazyverilog-lsp>
    )
    set_tests_properties(argument-hints-smoke PROPERTIES TIMEOUT 300)
    add_test(
        NAME config-report-smoke
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/config_report_smoke.py
                --binary $<TARGET_FILE:lazyverilog-lsp>
    )
    set_tests_properties(config-report-smoke PROPERTIES TIMEOUT 120)
    add_test(
        NAME autoinst-smoke
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/autoinst_smoke.py
                --binary $<TARGET_FILE:lazyverilog-lsp>
    )
    set_tests_properties(autoinst-smoke PROPERTIES TIMEOUT 120)
    add_test(
        NAME diagram-smoke
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/diagram_smoke.py
                --binary $<TARGET_FILE:lazyverilog-lsp>
    )
    set_tests_properties(diagram-smoke PROPERTIES TIMEOUT 120)
endif()
