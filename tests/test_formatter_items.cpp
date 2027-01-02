// Item facts: StructureParser (src/features/formatter_items.hpp), the item
// step of SyntaxPass.  Each case asserts the facts of the tokens it names.

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_message.hpp>

#include "config.hpp"
#include "features/formatter.hpp"
#include "features/formatter_lexer.hpp"
#include "features/formatter_branches.hpp"
#include "features/formatter_passes.hpp"
#include "features/formatter_token.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace {

using svfmt::ItemKind;

// One token's item facts, the parent named by its token's text.
struct ItemFacts {
    std::string text;
    bool code = false;
    bool starts = false;
    ItemKind kind = ItemKind::None;
    svfmt::TokenRole role = svfmt::TokenRole::None;
    svfmt::BracketKind bracket = svfmt::BracketKind::None;
    int level = 0;
    int block = 0;
    bool in_unit = false;
    svfmt::ItemBody body = svfmt::ItemBody::None;
    ItemKind member = ItemKind::None;
    std::string parent;
    size_t first = svfmt::npos;
    size_t index = 0;
};

// collect + read_regions + SyntaxPass, then each token's item facts.
std::vector<ItemFacts> items(const std::string& src, const FormatOptions& opts = FormatOptions{}) {
    svfmt::TokenStream tokens = svfmt::TokenCollector(src, opts).collect();
    svfmt::read_regions(tokens, opts);
    svfmt::SyntaxPass{}.run(tokens);
    std::vector<ItemFacts> out;
    for (size_t i = 0; i < tokens.size(); ++i) {
        const auto& s = tokens[i].immutable.syntax;
        ItemFacts f;
        f.text = tokens[i].lex.text;
        f.code = svfmt::is_code_token(tokens[i]);
        f.starts = s.starts_item;
        f.kind = s.item_kind;
        f.role = s.role;
        f.bracket = s.bracket;
        f.level = s.item_level;
        f.block = s.block_level;
        f.in_unit = s.in_outer_unit;
        f.body = s.item_body;
        f.member = s.member_kind;
        f.parent = s.item_parent < tokens.size() ? tokens[s.item_parent].lex.text : "";
        f.first = s.item_first;
        f.index = i;
        out.push_back(f);
    }
    return out;
}

// The `nth` (0-based) token spelled `text`.
const ItemFacts& tok(const std::vector<ItemFacts>& v, const std::string& text, int nth = 0) {
    for (const auto& f : v)
        if (f.text == text && nth-- == 0)
            return f;
    FAIL("no token `" << text << "`");
    static ItemFacts none;
    return none;
}

// The token starting with `prefix` (directives: `` `ifdef X ``).
const ItemFacts& tok_prefix(const std::vector<ItemFacts>& v, const std::string& prefix, int nth = 0) {
    for (const auto& f : v)
        if (f.text.rfind(prefix, 0) == 0 && nth-- == 0)
            return f;
    FAIL("no token starting `" << prefix << "`");
    static ItemFacts none;
    return none;
}

void check_start(const ItemFacts& f, ItemKind kind, int level, const std::string& parent = "") {
    INFO("token `" << f.text << "` #" << f.index);
    CHECK(f.starts);
    CHECK(f.first == f.index);
    CHECK(f.kind == kind);
    CHECK(f.level == level);
    CHECK(f.parent == parent);
}

std::string in_module(const std::string& body) { return "module m;\n" + body + "\nendmodule\n"; }

} // namespace

TEST_CASE("items: module items", "[formatter][items]") {
    const auto v = items("module m; wire a; assign b = c; sub u (.a(a)); endmodule\n");
    check_start(tok(v, "module"), ItemKind::BlockHeader, 0);
    check_start(tok(v, "wire"), ItemKind::Declaration, 1, "module");
    check_start(tok(v, "assign"), ItemKind::Statement, 1, "module");
    check_start(tok(v, "sub"), ItemKind::Instance, 1, "module");
    check_start(tok(v, "endmodule"), ItemKind::BlockFooter, 0);
    CHECK_FALSE(tok(v, "a").starts);
    CHECK_FALSE(tok(v, "b").starts);
    CHECK_FALSE(tok(v, "u").starts);
}

TEST_CASE("items: brace-less bodies", "[formatter][items]") {
    const auto v = items(in_module("initial if (a) x = 1; else y = 2;"));
    check_start(tok(v, "initial"), ItemKind::Statement, 1, "module");
    check_start(tok(v, "if"), ItemKind::BlockHeader, 2, "initial");
    check_start(tok(v, "x"), ItemKind::Statement, 3, "if");
    check_start(tok(v, "else"), ItemKind::BlockHeader, 2, "initial");
    check_start(tok(v, "y"), ItemKind::Statement, 3, "else");
    CHECK_FALSE(tok(v, "a").starts);
    CHECK(tok(v, "a").first == tok(v, "if").index);
}

TEST_CASE("items: a comment between else and if makes the if the else's body", "[formatter][items]") {
    // `else if (b)` is one header; `else` / `// c` / `if (b)` nests the `if`, as clang-format does.
    auto v = items(in_module("initial if (a) x = 1; else if (b) y = 2;"));
    CHECK_FALSE(tok(v, "if", 1).starts);
    CHECK(tok(v, "if", 1).first == tok(v, "else").index);
    v = items(in_module("initial if (a) x = 1; else // c\nif (b) y = 2;"));
    check_start(tok(v, "if", 1), ItemKind::BlockHeader, 3, "else");
    check_start(tok(v, "y"), ItemKind::Statement, 4, "if");
}

TEST_CASE("items: label prefix", "[formatter][items]") {
    const auto v = items(in_module("initial begin l1: x = 1; end"));
    const auto& l1 = tok(v, "l1");
    CHECK(l1.starts);
    CHECK(l1.kind == ItemKind::Label);
    CHECK(tok(v, ":").kind == ItemKind::Label);
    const auto& x = tok(v, "x");
    CHECK_FALSE(x.starts);
    CHECK(x.kind == ItemKind::Statement);
    CHECK(x.first == l1.index);
    CHECK(l1.level == 2);
    CHECK(l1.parent == "initial");
}

TEST_CASE("items: timing control", "[formatter][items]") {
    const auto v = items(in_module("initial begin #5 y = 1; @(posedge c) z = 2; end"));
    CHECK(tok(v, "#").starts);
    CHECK(tok(v, "@").starts);
    CHECK(tok(v, "#").kind == ItemKind::Statement);
    CHECK_FALSE(tok(v, "y").starts);
    CHECK_FALSE(tok(v, "z").starts);
    CHECK(tok(v, "y").first == tok(v, "#").index);
    CHECK(tok(v, "z").first == tok(v, "@").index);
}

TEST_CASE("items: case items", "[formatter][items]") {
    const auto v = items(in_module("always_comb case (s) A: x = 2; default: x = 0; endcase"));
    const auto& a = tok(v, "A");
    CHECK(a.starts);
    CHECK(a.kind == ItemKind::CaseItem);
    const auto& x = tok(v, "x");
    check_start(x, ItemKind::Statement, a.level + 1, "A");
    check_start(tok(v, "default"), ItemKind::CaseItem, a.level, "case");
    check_start(tok(v, "x", 1), ItemKind::Statement, a.level + 1, "default");
    check_start(tok(v, "endcase"), ItemKind::BlockFooter, tok(v, "case").level, "always_comb");
}

TEST_CASE("items: do-while", "[formatter][items]") {
    const auto v = items(in_module("initial do x++; while (c);"));
    const auto& d = tok(v, "do");
    check_start(d, ItemKind::BlockHeader, 2, "initial");
    check_start(tok(v, "x"), ItemKind::Statement, 3, "do");
    check_start(tok(v, "while"), ItemKind::Statement, d.level, d.parent);
    CHECK(tok(v, "while").role == svfmt::TokenRole::DoWhileWhile);
    CHECK_FALSE(tok(v, "c").starts);
}

TEST_CASE("items: colon roles", "[formatter][items]") {
    using svfmt::TokenRole;
    const auto v = items(in_module("initial begin\n"
                                   "  case (s)\n"
                                   "    A: x = 1;\n"
                                   "    c ? 1 : 2: x = 0;\n"
                                   "    default ;\n"
                                   "  endcase\n"
                                   "  case (s) inside\n"
                                   "    [1:2]: x = 2;\n"
                                   "  endcase\n"
                                   "  l1: y = 1;\n"
                                   "  begin : b\n"
                                   "  end\n"
                                   "end"));
    CHECK(tok(v, ":", 0).role == TokenRole::CaseItemColon);  // A:
    CHECK(tok(v, ":", 1).role == TokenRole::TernaryColon);   // c ? 1 :
    CHECK(tok(v, ":", 2).role == TokenRole::CaseItemColon);  // 2:
    CHECK(tok(v, ":", 3).role == TokenRole::RangeColon);     // [1:2]
    CHECK(tok(v, ":", 4).role == TokenRole::CaseItemColon);  // ]:
    CHECK(tok(v, ":", 5).role == TokenRole::LabelColon);     // l1:
    CHECK(tok(v, ":", 6).role == TokenRole::BlockNameColon); // begin : b
    // `default ;` -- a default item whose body is the null statement.
    const auto& d = tok(v, "default");
    check_start(d, ItemKind::CaseItem, tok(v, "A").level, "case");
    check_start(tok(v, ";", 3), ItemKind::Statement, d.level + 1, "default");
    // A case inside an assertion's property: its labels' colons too.
    const auto p = items(in_module("a: assert property (@(posedge c) case (s) 1: a; default: b; endcase);"));
    CHECK(tok(p, ":", 0).role == TokenRole::LabelColon);
    CHECK(tok(p, ":", 1).role == TokenRole::CaseItemColon);
    CHECK(tok(p, ":", 2).role == TokenRole::CaseItemColon);
}

TEST_CASE("items: loose case colons", "[formatter][items]") {
    using svfmt::TokenRole;
    // A case in a macro's arguments: a label inside an item's `begin` block
    // is no case item's colon; the next item's is.
    const auto v = items(in_module("initial `M(case (s) 1: begin a = 1; l: b = c ? d : e; end default: c = 0; endcase)"));
    CHECK(tok(v, ":", 0).role == TokenRole::CaseItemColon);  // 1:
    CHECK(tok(v, ":", 1).role != TokenRole::CaseItemColon);  // l:
    CHECK(tok(v, ":", 1).role != TokenRole::LabelColon);
    CHECK(tok(v, ":", 2).role == TokenRole::TernaryColon);   // d : e
    CHECK(tok(v, ":", 3).role == TokenRole::CaseItemColon);  // default:
    // A nested case is its own: its `endcase` leaves the enclosing case's
    // item inside its `begin` block.
    const auto n = items(in_module("initial `M(case (s) 1: begin case (t) 2: a = 1; endcase "
                                   "l: b = c ? d : e; end default: c = 0; endcase)"));
    CHECK(tok(n, ":", 0).role == TokenRole::CaseItemColon);  // 1:
    CHECK(tok(n, ":", 1).role == TokenRole::CaseItemColon);  // 2:
    CHECK(tok(n, ":", 2).role != TokenRole::CaseItemColon);  // l:
    CHECK(tok(n, ":", 3).role == TokenRole::TernaryColon);   // d : e
    CHECK(tok(n, ":", 4).role == TokenRole::CaseItemColon);  // default:
    // A `begin` inside the nested case's item.
    const auto b = items(in_module("initial `M(case (s) 1: case (t) 2: begin a = 1; l: b = 0; end "
                                   "3: x = 1; endcase default: c = 0; endcase)"));
    CHECK(tok(b, ":", 0).role == TokenRole::CaseItemColon);  // 1:
    CHECK(tok(b, ":", 1).role == TokenRole::CaseItemColon);  // 2:
    CHECK(tok(b, ":", 2).role != TokenRole::CaseItemColon);  // l:
    CHECK(tok(b, ":", 3).role == TokenRole::CaseItemColon);  // 3:
    CHECK(tok(b, ":", 4).role == TokenRole::CaseItemColon);  // default:
    // Two levels of nesting, each inside a `begin`.
    const auto t = items(in_module("initial `M(case (s) 1: begin case (t) 2: begin case (u) 3: a = 1; endcase "
                                   "l: b = 0; end endcase m: c = 1; end default: d = 0; endcase)"));
    CHECK(tok(t, ":", 0).role == TokenRole::CaseItemColon);  // 1:
    CHECK(tok(t, ":", 1).role == TokenRole::CaseItemColon);  // 2:
    CHECK(tok(t, ":", 2).role == TokenRole::CaseItemColon);  // 3:
    CHECK(tok(t, ":", 3).role != TokenRole::CaseItemColon);  // l:
    CHECK(tok(t, ":", 4).role != TokenRole::CaseItemColon);  // m:
    CHECK(tok(t, ":", 5).role == TokenRole::CaseItemColon);  // default:
}

TEST_CASE("items: label rules kept from before items", "[formatter][items]") {
    using svfmt::TokenRole;
    const auto v = items(in_module("initial begin\n"
                                   "  @e l3: x = 3;\n"
                                   "  @* l4: x = 4;\n"
                                   "  ##1 l5: x = 5;\n"
                                   "  #5 l6: x = 6;\n"
                                   "  assert (c) l7: x = 7;\n"
                                   "  randsequence (main)\n"
                                   "    main: first;\n"
                                   "    first: { l8: x = 8; };\n"
                                   "  endsequence\n"
                                   "end\n"
                                   "always @e l9: x = 9;\n"
                                   "always @(e) l10: x = 10;"));
    CHECK(tok(v, ":", 0).role == TokenRole::LabelColon);  // @e l3:
    CHECK(tok(v, ":", 1).role == TokenRole::LabelColon);  // @* l4:
    CHECK(tok(v, ":", 2).role == TokenRole::LabelColon);  // ##1 l5:
    CHECK(tok(v, ":", 3).role == TokenRole::LabelColon);  // #5 l6:
    CHECK(tok(v, ":", 4).role != TokenRole::LabelColon);  // assert (c) l7:
    CHECK(tok(v, ":", 5).role == TokenRole::LabelColon);  // main:
    CHECK(tok(v, ":", 6).role == TokenRole::LabelColon);  // first:
    CHECK(tok(v, ":", 7).role != TokenRole::LabelColon);  // { l8:
    CHECK(tok(v, ":", 8).role == TokenRole::LabelColon);  // always @e l9:
    CHECK(tok(v, ":", 9).role == TokenRole::LabelColon);  // always @(e) l10:
    // `4'b1???` holds digits, not conditionals.
    const auto d = items(in_module("always_comb casez (s) 4'b1???: x = 1; default: x = 0; endcase"));
    CHECK(tok(d, ":", 0).role == TokenRole::CaseItemColon);
    CHECK(tok(d, ":", 1).role == TokenRole::CaseItemColon);
}

TEST_CASE("items: every timing control leads its statement the same way", "[formatter][items]") {
    // Each source prints as the one with `#1` does.
    const std::string sources[] = {
        "module m;\ninitial #1 x = 1;\ninitial #1 begin\nx = 1;\nend\nalways #1 if (a) x = "
        "1;\nendmodule\n",
        "module m;\ninitial #1 // c\nx = 1;\ninitial #1 lbl: begin\nx = 1;\nend\nendmodule\n",
        "module m;\ninitial begin\n#1 lbl: x = 1;\ncase (s)\n1: #1 l: x = 1;\ndefault: #1 y = "
        "1;\nendcase\nend\nendmodule\n",
        "module m;\ninitial #1 `M(a)\ninitial begin\n#1 `M(a)\ny = 1;\n#1 #1 `M(a)\ny = "
        "1;\nend\nendmodule\n",
        "module m;\n`F(case (s) 1: #1 `M(a)\n2: x = 1; endcase)\nendmodule\n",
    };
    for (const std::string& source : sources) {
        const std::string expected = format_source(source, FormatOptions{});
        for (const std::string control :
             {"##1", "#(d)", "##(d)", "@e", "@(e)", "@e.f", "@*", "#`D", "##`D"}) {
            const auto with = [&](std::string text) {
                for (size_t at = 0; (at = text.find("#1", at)) != std::string::npos;
                     at += control.size())
                    text.replace(at, 2, control);
                return text;
            };
            INFO(with(source));
            CHECK(format_source(with(source), FormatOptions{}) == with(expected));
        }
    }
}

TEST_CASE("items: a do-while whose body is a macro", "[formatter][items]") {
    const auto v = items(in_module("initial begin do `STEP(i) while (i < 4); x = 1; end"));
    const auto& d = tok(v, "do");
    check_start(tok(v, "`STEP"), ItemKind::MacroItem, d.level + 1, "do");
    check_start(tok(v, "while"), ItemKind::Statement, d.level, d.parent);
    CHECK(tok(v, "while").role == svfmt::TokenRole::DoWhileWhile);
}

TEST_CASE("items: directive inside an item does not split it", "[formatter][items]") {
    const auto v = items("module m(input a,\n`ifdef X\n input b,\n`endif\n input c); endmodule\n");
    for (const auto& f : v) {
        if (!f.code)
            continue;
        INFO("token `" << f.text << "`");
        CHECK(f.starts == (f.text == "module" || f.text == "endmodule"));
    }
    const size_t module = tok(v, "module").index;
    CHECK(tok_prefix(v, "`ifdef").first == module);
    CHECK_FALSE(tok_prefix(v, "`ifdef").starts);
    CHECK(tok_prefix(v, "`endif").first == module);
    CHECK_FALSE(tok_prefix(v, "`endif").starts);
}

TEST_CASE("items: directive between items", "[formatter][items]") {
    const auto v = items(in_module("wire a;\n`ifdef X\nwire b;\n`endif"));
    check_start(tok_prefix(v, "`ifdef"), ItemKind::DirectiveLine, 1, "module");
    check_start(tok_prefix(v, "`endif"), ItemKind::DirectiveLine, 1, "module");
    check_start(tok(v, "wire", 1), ItemKind::Declaration, 1, "module");
}

TEST_CASE("items: format-off region", "[formatter][items]") {
    const auto v = items(in_module("assign a = b;\n// verilog_format: off\nwire   a ;\n// verilog_format: on\n"
                                   "assign c = d;"));
    check_start(tok(v, "assign"), ItemKind::Statement, 1, "module");
    check_start(tok(v, "assign", 1), ItemKind::Statement, 1, "module");
    check_start(tok(v, "endmodule"), ItemKind::BlockFooter, 0);
    // The region's verbatim text is an item of its own between them.
    for (const auto& f : v) {
        if (f.code || f.text.find("wire") == std::string::npos)
            continue;
        CHECK(f.starts);
        CHECK(f.level == 1);
    }
}

TEST_CASE("items: recovery never fails", "[formatter][items]") {
    const char* inputs[] = {
        "module m;\nwire a;\nassign a = b;\n",
        "module m;\nalways_comb case (s)\n1: x = 1;\nend\nendmodule\n",
        "module m;\nassign x = (a + ;\nendmodule\n",
        "module m;\nend\nwire a;\nendmodule\n",
        "module m;\n`M(\nendmodule\n",
        "module m(",
    };
    for (const char* src : inputs) {
        INFO(src);
        const auto v = items(src);
        for (const auto& f : v) {
            INFO("token `" << f.text << "` #" << f.index);
            if (f.code)
                CHECK(f.kind != ItemKind::None);
            CHECK(f.first <= f.index);
            CHECK(f.starts == (f.first == f.index));
        }
    }
}

TEST_CASE("items: blocks, else-if chains, assertions and macros", "[formatter][items]") {
    // A block opener after a header joins it; its footer stands at the
    // header's level.
    auto v = items(in_module("always_ff @(posedge clk) begin\nif (a) begin\nx <= 1;\nend else if (b) begin\n"
                             "x <= 2;\nend else\nx <= 3;\nend"));
    check_start(tok(v, "always_ff"), ItemKind::BlockHeader, 1, "module");
    CHECK_FALSE(tok(v, "@").starts);
    CHECK_FALSE(tok(v, "begin").starts);
    check_start(tok(v, "if"), ItemKind::BlockHeader, 2, "always_ff");
    check_start(tok(v, "x"), ItemKind::Statement, 3, "if");
    check_start(tok(v, "end"), ItemKind::BlockFooter, 2, "always_ff");
    check_start(tok(v, "else"), ItemKind::BlockHeader, 2, "always_ff");
    CHECK_FALSE(tok(v, "if", 1).starts);
    check_start(tok(v, "x", 1), ItemKind::Statement, 3, "else");
    check_start(tok(v, "else", 1), ItemKind::BlockHeader, 2, "always_ff");
    check_start(tok(v, "x", 2), ItemKind::Statement, 3, "else");
    check_start(tok(v, "end", 2), ItemKind::BlockFooter, 1, "module");

    v = items(in_module("a_x: assert property (@(posedge c) a) else $error(\"x\");\nwire w;"));
    check_start(tok(v, "a_x"), ItemKind::Label, 1, "module");
    CHECK(tok(v, "assert").first == tok(v, "a_x").index);
    check_start(tok(v, "else"), ItemKind::BlockHeader, 1, "module");
    check_start(tok(v, "$error"), ItemKind::Statement, 2, "else");
    check_start(tok(v, "wire"), ItemKind::Declaration, 1, "module");

    // A macro statement end (MacroItemEnd) ends its item.
    v = items(in_module("initial begin\n`uvm_info(\"a\", \"b\", UVM_LOW)\nx = 1;\nend"));
    check_start(tok(v, "`uvm_info"), ItemKind::MacroItem, 2, "initial");
    check_start(tok(v, "x"), ItemKind::Statement, 2, "initial");

    // Comments: own-line between items, trailing on the item they trail.
    v = items(in_module("wire a; // t\n// own\nwire b;"));
    const auto& t = tok(v, "// t");
    CHECK_FALSE(t.starts);
    CHECK(t.first == tok(v, "wire").index);
    check_start(tok(v, "// own"), ItemKind::CommentLine, 1, "module");

    // Class methods behind qualifiers, constraint blocks.
    v = items("class c;\nrand bit x;\nconstraint k { x == 1; }\nvirtual function void f();\nendfunction\n"
              "endclass\n");
    check_start(tok(v, "class"), ItemKind::BlockHeader, 0);
    check_start(tok(v, "rand"), ItemKind::Declaration, 1, "class");
    check_start(tok(v, "constraint"), ItemKind::BlockHeader, 1, "class");
    check_start(tok(v, "x", 1), ItemKind::Statement, 2, "constraint");
    check_start(tok(v, "}"), ItemKind::BlockFooter, 1, "class");
    check_start(tok(v, "virtual"), ItemKind::BlockHeader, 1, "class");
    CHECK_FALSE(tok(v, "function").starts);
    check_start(tok(v, "endfunction"), ItemKind::BlockFooter, 1, "class");
    check_start(tok(v, "endclass"), ItemKind::BlockFooter, 0);
}

TEST_CASE("items: a block macro body, an assertion's action, a format-off block", "[formatter][items][body-extents]") {
    // A block macro after a header is the header's body, a statement that
    // opens a block: one level deeper, its items deeper still.
    FormatOptions opts;
    opts.macros.block_begin_like.push_back("MY_BEGIN");
    opts.macros.block_end_like.push_back("MY_END");
    auto v = items(in_module("always_comb `MY_BEGIN(b)\nx = 1;\n`MY_END\nwire w;"), opts);
    check_start(tok(v, "always_comb"), ItemKind::Statement, 1, "module");
    check_start(tok(v, "`MY_BEGIN"), ItemKind::BlockHeader, 2, "always_comb");
    check_start(tok(v, "x"), ItemKind::Statement, 3, "`MY_BEGIN");
    check_start(tok(v, "`MY_END"), ItemKind::BlockFooter, 2, "always_comb");
    check_start(tok(v, "wire"), ItemKind::Declaration, 1, "module");

    // An assertion's action stands at the assertion's level; its `else`'s
    // body is one deeper, as an `if`'s.
    v = items(in_module("initial begin\nassert (c) x = 1; else y = 2;\nend"));
    check_start(tok(v, "assert"), ItemKind::BlockHeader, 2, "initial");
    check_start(tok(v, "x"), ItemKind::Statement, 2, "assert");
    check_start(tok(v, "else"), ItemKind::BlockHeader, 2, "initial");
    check_start(tok(v, "y"), ItemKind::Statement, 3, "else");
    check_start(tok(v, "end"), ItemKind::BlockFooter, 1, "module");

    // A format-off region that leaves a `begin` open joins its header as the
    // `begin` would: the block's items are the header's.
    v = items(in_module("always_comb\n// verilog_format: off\nbegin\n// verilog_format: on\nz = 1;\nend\nwire w;"));
    check_start(tok(v, "always_comb"), ItemKind::BlockHeader, 1, "module");
    check_start(tok(v, "z"), ItemKind::Statement, 2, "always_comb");
    check_start(tok(v, "end"), ItemKind::BlockFooter, 1, "module");
    check_start(tok(v, "wire"), ItemKind::Declaration, 1, "module");
    CHECK(tok(v, "always_comb").body == svfmt::ItemBody::Block);
}

TEST_CASE("items: what a header owns", "[formatter][items][body-extents]") {
    using svfmt::ItemBody;
    // Written on the header item's first token, where the parser opens the
    // header's frame; IndentPass and WrapPass read it.
    auto v = items(in_module("always_comb if (a) x = 1; else begin y = 2; end\nwire w;"));
    CHECK(tok(v, "always_comb").body == ItemBody::BraceLess);
    CHECK(tok(v, "if").body == ItemBody::BraceLess);
    CHECK(tok(v, "else").body == ItemBody::Block);
    CHECK(tok(v, "x").body == ItemBody::None);
    CHECK(tok(v, "module").body == ItemBody::Block);
    v = items(in_module("always_comb case (s) A: x = 1; endcase"));
    CHECK(tok(v, "case").body == ItemBody::Block);
    CHECK(tok(v, "A").body == ItemBody::BraceLess);
    v = items(in_module("initial begin assert (c) x = 1; else y = 2; end"));
    CHECK(tok(v, "assert").body == ItemBody::Action);
    CHECK(tok(v, "else").body == ItemBody::BraceLess);
    // A scope opened and closed inside the header is no block of its.
    v = items(in_module("initial if (!x.randomize() with { a == 1; }) y = 1;"));
    CHECK(tok(v, "if").body == ItemBody::BraceLess);
    check_start(tok(v, "y"), ItemKind::Statement, 3, "if");

    // After a macro invocation that ends no item, a control keyword starts
    // the next item; the macro carries no MacroItemEnd.
    v = items(in_module("initial begin\nx = 3 `SEMI `FOO(a, b) if (a) y = 1;\nend"));
    check_start(tok(v, "x"), ItemKind::Statement, 2, "initial");
    check_start(tok(v, "if"), ItemKind::BlockHeader, 2, "initial");
    CHECK(tok(v, "if").body == ItemBody::BraceLess);
    check_start(tok(v, "y"), ItemKind::Statement, 3, "if");
    CHECK(tok(v, ")", 0).role != svfmt::TokenRole::MacroItemEnd);
}

TEST_CASE("items: operator roles", "[formatter][items]") {
    using svfmt::TokenRole;
    // A `<=` is a nonblocking assignment only as its item's assignment.
    auto v = items(in_module("always_ff @(posedge c) a <= b;"));
    CHECK(tok(v, "<=").role == TokenRole::NonblockingAssign);
    v = items(in_module("always_comb if (a <= b) x = 1;"));
    CHECK(tok(v, "<=").role == TokenRole::RelationalLessEqual);
    v = items(in_module("always_comb x = a <= b;"));
    CHECK(tok(v, "<=").role == TokenRole::RelationalLessEqual);
    v = items(in_module("always_ff @(posedge c) begin q <= a <= b; r <= 1; end"));
    CHECK(tok(v, "<=", 0).role == TokenRole::NonblockingAssign);
    CHECK(tok(v, "<=", 1).role == TokenRole::RelationalLessEqual);
    CHECK(tok(v, "<=", 2).role == TokenRole::NonblockingAssign);
    // A `<=` with no left operand (half-written: `q = 1;` then `<= d;`) is
    // in prefix position; it still assigns, but continues nothing.
    v = items(in_module("always_ff @(posedge c) begin q = 1; <= d; end"));
    CHECK(tok(v, "<=").role == TokenRole::PrefixOperator);
    // No left operand wins over a delimiter or an earlier assignment: there
    // is nothing for the `<=` to compare.
    v = items(in_module("initial x = {a; <= b};"));
    CHECK(tok(v, "<=").role == TokenRole::PrefixOperator);
    v = items(in_module("always_comb if (<= b) x = 1;"));
    CHECK(tok(v, "<=").role == TokenRole::PrefixOperator);
    // So is one a branch run leaves after a `;` (run 0 takes `ifdef A); the
    // merged stream takes the role from that run.
    {
        FormatOptions opts;
        svfmt::TokenStream tokens = svfmt::TokenCollector(
            in_module("initial begin\n`ifdef A\nq = 1;\n`else\nq = 1\n`endif\n<= d;\nend"), opts).collect();
        std::vector<svfmt::TokenStream> runs;
        svfmt::format_tokens(tokens, opts, &runs);
        REQUIRE(runs.size() == 2);
        auto le_role = [](const svfmt::TokenStream& ts) {
            for (const auto& t : ts)
                if (t.lex.text == "<=")
                    return t.immutable.syntax.role;
            return TokenRole::None;
        };
        CHECK(le_role(runs[0]) == TokenRole::PrefixOperator);
        CHECK(le_role(runs[1]) == TokenRole::RelationalLessEqual);
        CHECK(le_role(tokens) == TokenRole::PrefixOperator);
    }

    // An operator in prefix position is unary.
    v = items(in_module("assign y = -a;"));
    CHECK(tok(v, "-").role == TokenRole::PrefixOperator);
    v = items(in_module("assign y = a - -b;"));
    CHECK(tok(v, "-", 0).role == TokenRole::None);
    CHECK(tok(v, "-", 1).role == TokenRole::PrefixOperator);
    v = items(in_module("assign y = ~^x;"));
    CHECK(tok(v, "~^").role == TokenRole::PrefixOperator);
    v = items(in_module("always_comb y = x++ - a;"));
    CHECK(tok(v, "++").role == TokenRole::None);
    CHECK(tok(v, "-").role == TokenRole::None);

    // A declaration's unpacked dimension (its packed one is
    // PackedDimensionOpen).
    v = items(in_module("logic [7:0] m [4];"));
    CHECK(tok(v, "[", 0).role == TokenRole::PackedDimensionOpen);
    CHECK(tok(v, "[", 1).role == TokenRole::TrailingDimensionOpen);
    v = items(in_module("assign y = m[4];"));
    CHECK(tok(v, "[").role == TokenRole::None);
}

TEST_CASE("items: a macro's line break continues its item or ends it, never both", "[formatter][items]") {
    using svfmt::TokenRole;
    // `` st = en `SEMI `` / `if (...)`, `` x = `FOO `` / `end`: nothing
    // carries the item on past the user's break, so the macro ends it
    // (MacroItemEnd) and the next token starts an item; `` assign y = `A ``
    // / `+ b;` goes on (MacroLineBreak), and `+` starts none.
    auto v = items(in_module("always_comb begin\nst = en `SEMI\nif (!rst_n) st = '0;\nelse st = 1;\n"
                             "x = `FOO\nend\nassign y = `A\n+ b;"));
    CHECK(tok(v, "`SEMI").role == TokenRole::MacroItemEnd);
    check_start(tok(v, "if"), ItemKind::BlockHeader, tok(v, "st").level, "always_comb");
    CHECK(tok(v, "`FOO").role == TokenRole::MacroItemEnd);
    CHECK(tok(v, "`A").role == TokenRole::MacroLineBreak);
    CHECK_FALSE(tok(v, "+").starts);
    // One fact per break: no MacroLineBreak is followed by an item start.
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i].role != TokenRole::MacroLineBreak)
            continue;
        size_t n = i + 1;
        while (n < v.size() && !v[n].code)
            ++n;
        CAPTURE(v[i].text);
        CHECK((n == v.size() || !v[n].starts));
    }
}

TEST_CASE("items: instance and gate brackets", "[formatter][items]") {
    using svfmt::BracketKind;
    using svfmt::TokenRole;
    auto v = items(in_module("sub #(.W(8)) u (.a(a));"));
    CHECK(tok(v, "(", 0).bracket == BracketKind::InstanceParams);
    CHECK(tok(v, ")", 1).bracket == BracketKind::InstanceParams);
    CHECK(tok(v, "(", 1).bracket != BracketKind::InstanceParams);  // .W(
    CHECK(tok(v, "(", 2).bracket == BracketKind::InstancePorts);
    CHECK(tok(v, "(", 3).bracket != BracketKind::InstancePorts);  // .a(
    CHECK(tok(v, "#").role == TokenRole::ParameterHash);

    v = items(in_module("sub #(2) u2 (a), u3 (b);"));
    CHECK(tok(v, "(", 0).bracket == BracketKind::InstanceParams);
    CHECK(tok(v, "(", 1).bracket == BracketKind::InstancePorts);
    CHECK(tok(v, "(", 2).bracket == BracketKind::InstancePorts);

    v = items(in_module("and g1 (y, a, b);"));
    CHECK(tok(v, "(").bracket == BracketKind::GateTerminals);
    CHECK(tok(v, ")").bracket == BracketKind::GateTerminals);

    v = items("bind fifo chk #(.D(4)) u_chk (.clk(clk));\n");
    CHECK(tok(v, "(", 0).bracket == BracketKind::InstanceParams);
    CHECK(tok(v, "(", 2).bracket == BracketKind::InstancePorts);

    // A call is no instance.
    v = items(in_module("initial foo(a);"));
    CHECK(tok(v, "(").bracket != BracketKind::InstancePorts);

    // A delay's `#(`.
    v = items(in_module("initial #(d) x = 1;"));
    CHECK(tok(v, "#").role == TokenRole::DelayHash);
    CHECK(tok(v, "(").bracket == BracketKind::Grouping);
    CHECK(tok(v, ")").bracket == BracketKind::Grouping);
    for (const char* src : {"initial x <= #(5) y;", "always #(5) clk = ~clk;", "assign #(1, 2) y = a;",
                            "initial #(1:2:3) x = 1;"}) {
        INFO(src);
        v = items(in_module(src));
        CHECK(tok(v, "#").role == TokenRole::DelayHash);
        CHECK(tok(v, "(").bracket == BracketKind::Grouping);
        CHECK(tok(v, ")").bracket == BracketKind::Grouping);
    }
    // A type's parameters in a statement stay a parameter list.
    v = items(in_module("initial x = cls#(8)::f();"));
    CHECK(tok(v, "#").role == TokenRole::ParameterHash);
    CHECK(tok(v, "(", 0).bracket == BracketKind::ParamList);
}

// A macro that is an argument or an element -- a separator or a closer follows
// it -- ends no item and no line, whatever its [format.macros] role.
TEST_CASE("items: a macro before a separator or a closer ends nothing", "[formatter][items]") {
    const std::vector<std::string> statements = {
        "initial `CHK(@, c)",      "initial `CHK(c, @)",  "initial foo(@, b);",
        "initial foo(b, bar(@));", "initial x = {@, b};", "initial x = '{a: @, b: c};",
        "initial x = b[@];",       "assign y = (@);",     "sub u (.a(@), .b(c));",
        "sub #(.P(@)) u (.a(b));", "initial @;",          "`CHK(@, c)",
    };
    for (auto list : {&MacroOptions::statement_like, &MacroOptions::declaration_like,
                      &MacroOptions::block_begin_like, &MacroOptions::block_end_like,
                      &MacroOptions::statement_terminator_like})
        for (const std::string& statement : statements)
            for (const char* call : {"", "(q, r)", "()"}) {
                FormatOptions opts;
                (opts.macros.*list).push_back("W");
                const auto formatted = [&](const std::string& name) {
                    std::string code = statement;
                    code.replace(code.find('@'), 1, name + call);
                    return format_source("module m;\n" + code + "\nendmodule\n", opts);
                };
                const std::string out = formatted("`W");
                CAPTURE(statement, call, out);
                std::string plain = out;
                plain.replace(plain.find("`W"), 1, "w");
                CHECK(plain == formatted("wW"));
                CHECK(format_source(out, opts) == out);
            }
    // The built-in UVM macros, with no configuration.
    CHECK(format_source("module m;\ninitial `CHK(`uvm_error(\"a\", \"b\"), c)\nendmodule\n", {}) ==
          "module m;\n  initial\n    `CHK(`uvm_error(\"a\", \"b\"), c)\nendmodule\n");
    // Several statements in one argument still take a line each.
    CHECK(
        format_source(
            "module m;\ninitial begin\n`W(`uvm_info(\"a\", \"b\", UVM_LOW) `uvm_info(\"c\", \"d\", "
            "UVM_LOW))\nend\nendmodule\n",
            {}) == "module m;\n  initial begin\n    `W(`uvm_info(\"a\", \"b\", UVM_LOW)\n      "
                   "`uvm_info(\"c\", \"d\", UVM_LOW))\n  end\nendmodule\n");
}

// Review Focus 2: an unconfigured macro on its own line keeps the item
// boundary today's output puts after it (each shape's output checked with the
// binary before the parser decided macro ends).  The decision is a role on the
// invocation's last token: MacroItemEnd where the macro ends its item -- the
// next token starts one, or the next list element -- and MacroLineBreak where
// the line after it continues the item.
TEST_CASE("items: unknown macro boundaries", "[formatter][items]") {
    using svfmt::TokenRole;
    // (a) Inside an `assign`'s right-hand side the next line continues it.
    auto v = items(in_module("assign y = `M(x)\n  + b;\nassign v = {`M(x)\n  , b};"));
    CHECK_FALSE(tok(v, "`M").starts);
    CHECK_FALSE(tok(v, "+").starts);
    CHECK(tok(v, ")", 0).role == TokenRole::MacroLineBreak);
    // A `,` after it is the formatter's to place.
    CHECK(tok(v, ")", 1).role == TokenRole::None);
    CHECK_FALSE(tok(v, ",").starts);

    // (b) Between module items it is an item of its own.
    v = items(in_module("wire a;\n`M(x)\nwire b;\n`N\nassign c = d;"));
    check_start(tok(v, "`M"), ItemKind::MacroItem, 1, "module");
    CHECK(tok(v, ")").role == TokenRole::MacroItemEnd);
    check_start(tok(v, "wire", 1), ItemKind::Declaration, 1, "module");
    check_start(tok(v, "`N"), ItemKind::MacroItem, 1, "module");
    CHECK(tok(v, "`N").role == TokenRole::MacroItemEnd);
    check_start(tok(v, "assign"), ItemKind::Statement, 1, "module");

    // (c) In a port list it ends its list element; the list stays one item.
    v = items("module m (\n  input a,\n  `M(x)\n  input b\n);\nsub u (.a(a),\n  `CONN\n  .c(c));\nendmodule\n");
    CHECK(tok(v, ")", 0).role == TokenRole::MacroItemEnd);
    CHECK_FALSE(tok(v, "input", 1).starts);
    CHECK(tok(v, "input", 1).first == tok(v, "module").index);
    CHECK(tok(v, "`CONN").role == TokenRole::MacroItemEnd);
    CHECK_FALSE(tok(v, ".", 1).starts);

    // (d) As a case item's body it ends the case item; so does one standing
    // where labels would (`` `INCLUDE_ITEMS(f) `` / `default:`).
    v = items(in_module("always_comb case (s)\n  1: `M(x)\n  2: y = 0;\n  `INC(f)\n  default: y = 1;\nendcase"));
    const auto& one = tok(v, "1");
    check_start(tok(v, "`M"), ItemKind::MacroItem, one.level + 1, "1");
    CHECK(tok(v, ")", 1).role == TokenRole::MacroItemEnd);
    check_start(tok(v, "2"), ItemKind::CaseItem, one.level, "case");
    check_start(tok(v, "`INC"), ItemKind::MacroItem, one.level, "case");
    CHECK(tok(v, ")", 2).role == TokenRole::MacroItemEnd);
    check_start(tok(v, "default"), ItemKind::CaseItem, one.level, "case");
    CHECK(tok(v, ":", 2).role == TokenRole::CaseItemColon);

    // (e) Before an `else` it is the `if`'s whole body.
    v = items(in_module("initial if (c) `M(x)\nelse y = 0;"));
    const auto& i = tok(v, "if");
    check_start(tok(v, "`M"), ItemKind::MacroItem, i.level + 1, "if");
    CHECK(tok(v, ")", 1).role == TokenRole::MacroItemEnd);
    check_start(tok(v, "else"), ItemKind::BlockHeader, i.level, "initial");

    // A macro after one its configured role ends stands where an item
    // starts (the `y` line is no continuation).
    FormatOptions opts;
    opts.macros.statement_like = {"MY_STMT"};
    v = items(in_module("initial begin\nx = 1 `MY_STMT(a) `M(b)\ny = 2;\nend"), opts);
    CHECK(tok(v, ")", 0).role == TokenRole::MacroItemEnd);
    check_start(tok(v, "`M"), ItemKind::MacroItem, tok(v, "x").level, "initial");
    CHECK(tok(v, ")", 1).role == TokenRole::MacroItemEnd);
    check_start(tok(v, "y"), ItemKind::Statement, tok(v, "x").level, "initial");
}

TEST_CASE("items: brace-body members", "[formatter][items]") {
    // A struct body's members are no items; each one's first token carries
    // its kind: after the body's `{`, a member's `;`, a macro that ends one
    // and a nested block's `}`.  The body's `}` starts none.
    auto v = items(in_module("typedef struct packed {\n  logic [7:0] a;\n  `CSR(b)\n  my_t c;\n"
                             "  union packed { logic x; } u;\n} s_t;"));
    CHECK(tok(v, "typedef").starts);
    CHECK(tok(v, "logic", 0).member == ItemKind::Declaration);
    CHECK_FALSE(tok(v, "logic", 0).starts);
    CHECK(tok(v, "`CSR").member == ItemKind::MacroItem);
    CHECK(tok(v, "my_t").member == ItemKind::Declaration);
    CHECK(tok(v, "union").member == ItemKind::Declaration);
    CHECK(tok(v, "logic", 1).member == ItemKind::Declaration);
    CHECK(tok(v, "u").member == ItemKind::None);
    CHECK(tok(v, "}", 1).member == ItemKind::None);
    CHECK(tok(v, "s_t").member == ItemKind::None);
    // A statement block inside parentheses holds members; one the walk
    // splits (`constraint c {`) holds items.
    v = items("class k;\nfunction void f();\nif (!randomize() with { a < b; if (a) { b > 2; } c; }) x = 1;\n"
              "endfunction\nconstraint cc { a < b; }\nendclass\n");
    CHECK(tok(v, "a", 0).member == ItemKind::Statement);
    CHECK(tok(v, "if", 1).member == ItemKind::Statement);
    CHECK(tok(v, "b", 1).member == ItemKind::Statement);
    CHECK(tok(v, "c").member == ItemKind::Statement);
    CHECK(tok(v, "a", 2).starts);
    CHECK(tok(v, "a", 2).member == ItemKind::None);
}

TEST_CASE("items: commas", "[formatter][items]") {
    using svfmt::TokenRole;
    // A `,` at its item's (or brace-body member's) own depth separates the
    // item's parts; any other one its bracket's elements.
    auto v = items(in_module("logic a, b;\nsub u1 (.a(a), .b(b)), u2 ();\nassign c = {d, e};\n"
                             "typedef struct packed { logic x, y; } s_t;"));
    CHECK(tok(v, ",", 0).role == TokenRole::ItemComma);
    CHECK(tok(v, ",", 1).role == TokenRole::ListComma);
    CHECK(tok(v, ",", 2).role == TokenRole::ItemComma);
    CHECK(tok(v, ",", 3).role == TokenRole::ListComma);
    CHECK(tok(v, ",", 4).role == TokenRole::ItemComma);
    v = items(in_module("always_comb case (s)\n  A, B: x = 1;\nendcase"));
    CHECK(tok(v, ",").role == TokenRole::ItemComma);
}

TEST_CASE("items: macro rows in an expression", "[formatter][items]") {
    using svfmt::TokenRole;
    // An invocation right after another one in an expression: the one
    // before it ends with ExpressionMacroEnd.  A row that starts its item
    // is none.
    auto v = items(in_module("assign x = `X(a) `X(b) `Y;\nassign y = a + `P `Q(c);\n"
                             "initial begin\n`REG `NAME(x);\nend"));
    CHECK(tok(v, ")", 0).role == TokenRole::ExpressionMacroEnd);
    CHECK(tok(v, ")", 1).role == TokenRole::ExpressionMacroEnd);
    CHECK(tok(v, "`Y").role == TokenRole::None);
    CHECK(tok(v, "`P").role == TokenRole::ExpressionMacroEnd);
    CHECK(tok(v, "`REG").role != TokenRole::ExpressionMacroEnd);
    // A break the user wrote after one stays (MacroLineBreak).
    v = items(in_module("assign x = `X(a)\n`X(b);"));
    CHECK(tok(v, ")", 0).role == TokenRole::MacroLineBreak);
}

TEST_CASE("items: the ; after a property's or a production's case is its footer's",
          "[formatter][items]") {
    auto v = items(in_module("property p;\ncase (s)\n1: case (t) 2: a; endcase // c\n;\ndefault: "
                             "b;\nendcase // d\n;\nendproperty"));
    for (const int nth : {2, 4}) { // after `a;`, and after `b;`
        const auto& semi = tok(v, ";", nth + 1);
        INFO(nth);
        CHECK_FALSE(semi.starts);
        CHECK(semi.kind == ItemKind::BlockFooter);
        CHECK(semi.block == tok(v, "endcase", nth / 2 - 1).block);
    }
    v = items(in_module(
        "initial begin\nrandsequence (m)\nm: case (s) 1: x; endcase // c\n;\nendsequence\nend"));
    CHECK_FALSE(tok(v, ";", 2).starts);
    // After a statement's `case` it is a null statement.
    v = items(in_module("initial begin\ncase (s) 1: x = 1; endcase;\nend"));
    CHECK(tok(v, ";", 2).starts);
}

TEST_CASE("items: declarations var_declaration lines up", "[formatter][items]") {
    using svfmt::TokenRole;
    auto starts = [](const std::vector<ItemFacts>& v, const std::string& text, int nth = 0) {
        return tok(v, text, nth).role == TokenRole::DeclarationStart;
    };
    auto v = items(in_module("logic [7:0] a;\nconst int b = 1;\nmy_t c = 2;\npkg::cfg_t [3:0] d;\n"
                             "virtual my_if vif;\n(* keep *) logic e;\ntri0 t;"));
    CHECK(starts(v, "logic", 0));
    CHECK(tok(v, "[", 0).role == TokenRole::PackedDimensionOpen);
    CHECK(starts(v, "const"));
    CHECK(starts(v, "my_t"));
    CHECK(starts(v, "pkg"));
    CHECK(tok(v, "[", 1).role == TokenRole::PackedDimensionOpen);
    CHECK(starts(v, "virtual"));
    CHECK(starts(v, "logic", 1));
    CHECK(starts(v, "tri0"));
    // Not one: a cast, a subroutine, a port, an instance, an assignment to
    // a select, a member select, a comparison, a `local::` scope.
    v = items(in_module("initial begin\nvoid'(f());\narr[i] <= d;\nifs[i].ready = r;\nlocal::x = 1;\n"
                        "data[0] < data[1];\nend\nmemory u_mem();\ninput a;\n"
                        "static function int f(); endfunction\nlocalparam P = 1;"));
    for (const auto& f : v)
        CHECK_FALSE(f.role == TokenRole::DeclarationStart);
    // A struct body's members are read too.
    v = items(in_module("typedef struct packed {\n  logic [3:0] a;\n  my_t b;\n} s_t;"));
    CHECK_FALSE(starts(v, "typedef"));
    CHECK(starts(v, "logic"));
    CHECK(starts(v, "my_t"));
    // A declaration the items put inside another item is none
    // (`` x = `FOO `` / `logic y;`: the user's break after the macro carries
    // the statement on).
    v = items(in_module("initial begin\nx = `FOO\nlogic y;\nend"));
    CHECK_FALSE(starts(v, "logic"));
}

TEST_CASE("items: a declaration's declarators and initializers", "[formatter][items]") {
    using svfmt::TokenRole;
    auto roles = [](const std::vector<ItemFacts>& v, TokenRole role) {
        std::string out;
        for (const ItemFacts& f : v)
            if (f.role == role)
                out += (out.empty() ? "" : " ") + f.text;
        return out;
    };
    auto names = [&](const std::string& body) { return roles(items(in_module(body)), TokenRole::DeclaratorName); };
    auto assigns = [&](const std::string& body) {
        return roles(items(in_module(body)), TokenRole::InitializerAssign).size() / 2 + 1; // `= =`
    };
    // Every declarator's, not a name in its type, dimensions or initializer.
    CHECK(names("logic [W-1:0] a, b [D], c = {d, e}, f;") == "a b c f");
    CHECK(names("pkg::cfg_t #(X, Y) t = '{k: v}, u;") == "t u");
    CHECK(names("my_if.mp ifp, ifq;") == "ifp ifq");
    CHECK(names("genvar i, j;\ntri0 #(1, 2) n1, n2;") == "i j n1 n2");
    CHECK(names("(* keep = 1 *) logic e;") == "e");
    CHECK(names("logic `CAT(foo, _q), g;") == "`CAT g");
    CHECK(names("logic a, , b;") == "a b");
    // A macro beside a word is a range or an attribute, on every declarator.
    CHECK(names("logic a `KEEP, b `KEEP;\nmy_t c `KEEP(1) [2];\nwire `W d;") == "a b c d");
    CHECK(names("my_t `NM;\npkg::t `NM(a) `KEEP;\noutput reg q `KEEP;") == "`NM `NM q");
    // Past the whole type, whatever stands before it.
    CHECK(names("rand my_t `NM;\nlocal pkg::t `NM;\nconst static p::c#(1)::t `NM;\nwire my_t `NM;\n"
                "tri p::t `NM;\nvirtual my_if.mp `NM;\nvirtual interface my_if #(8).mp `NM;\nvar p::t `NM;") ==
          "`NM `NM `NM `NM `NM `NM `NM `NM");
    CHECK(names("rand my_t a `KEEP;\nwire [1:0] b `KEEP;\nvirtual my_if.mp c `KEEP;\nwire signed d `KEEP;\nwire e;") ==
          "a b c d e");
    CHECK(names("wire #DLY `NM(a);\nwire #`DLY `NM;\nwire my_t #T::D `NM;\ntri (strong0, pull1) #DLY `NM;\n"
                "wire logic [1:0] #D `NM;\nwire [1:0] #`D `NM;") == "`NM `NM `NM `NM `NM `NM");
    CHECK(names("wire #DLY a `KEEP;\nwire (strong0, pull1) #(D, 2) b;\ntri vectored [1:0] #D c `KEEP;\nwire my_t #1 d;") ==
          "a b c d");
    CHECK(names("typedef struct packed { logic x, y; } s_t;") == "x y");
    CHECK(assigns("int a = 1, b, c = (d == e) ? f : g;") == 2);
    // A port declared in a body, not a clocking block's signal.
    CHECK(names("input my_cls#(int, 3)::t [1:0] a = {x, y}, b;") == "a b");
    CHECK(names("output (* k = {a, b} *) reg q [2] = '{0, 1};") == "q");
    CHECK(assigns("output reg a = 1, b, c = f(d, e);") == 2);
    CHECK(names("clocking cb @(posedge c); input v, w; endclocking").empty());
    // A header's, too, but for an explicit port's and a non-ANSI name.
    auto ports = [&](const std::string& list, TokenRole role) {
        return roles(items("module m (" + list + ");\nendmodule\n"), role);
    };
    CHECK(ports("input logic [1:0] a = {x, y}, b, bus_if.master c [2]", TokenRole::DeclaratorName) == "a b c");
    CHECK(ports("input a = 1, .b(c[1]), output .d(e), my_t f", TokenRole::DeclaratorName) == "a f");
    CHECK(ports("input a,\n`PORTS\noutput b", TokenRole::DeclaratorName) == "a b");
    CHECK(ports("input a = 1\n`PORTS\noutput b", TokenRole::DeclaratorName) == "a b");
    // A bare macro that ends its line keeps that role; the type before it is
    // no name.
    CHECK(ports("input my_t `NM\n`ifdef W\n[7:0]\n`endif\n, b", TokenRole::DeclaratorName) == "b");
    CHECK(ports("input my_t `NM(a)\n`ifdef W\n[7:0]\n`endif\n, b", TokenRole::DeclaratorName) == "`NM b");
    CHECK(ports("a = '{1, 2}, b", TokenRole::DeclaratorName) == "a b");
    CHECK(ports("input logic a `KEEP, `W b, output my_t c `KEEP(1)", TokenRole::DeclaratorName) == "a b c");
    CHECK(ports("input my_t `NM(a) `KEEP, input `T e, input var my_t `NM(f), output g", TokenRole::DeclaratorName) ==
          "`NM e `NM g");
    CHECK(ports("input p::t `NM, output wire my_t `NM, p::t `NM, my_if.mp `NM, interface.mp `NM, interface `NM",
                TokenRole::DeclaratorName) == "`NM `NM `NM `NM `NM `NM");
    CHECK(ports("my_if.mp a `KEEP, input [1:0] b `KEEP, interface.mp c, interface d, input p::t e",
                TokenRole::DeclaratorName) == "a b c d e");
    CHECK(ports("input [1:0] a = f(x, y), b = c == d", TokenRole::InitializerAssign) == "= =");
    CHECK(ports("a, b", TokenRole::DeclaratorName).empty());
    CHECK(ports("{a, b}, bb", TokenRole::DeclaratorName).empty());
    // What declares neither has none.
    for (const char* body : {"assign a = b;", "localparam P = 1;", "sub u (.a(b));",
                             "always_comb begin x = 1; y[2] <= z; end", "typedef enum { A = 1, B } e_t;",
                             "enum { A, B } x;", "static enum { A, B } x = A;",
                             "typedef logic [3:0] n_t;", "function int f(int p = 1); return p; endfunction"}) {
        INFO(body);
        CHECK(names(body).empty());
        CHECK(roles(items(in_module(body)), TokenRole::InitializerAssign).empty());
    }
}

TEST_CASE("items: what an item assigns with, where a declaration ends and what a port starts with",
          "[formatter][items]") {
    using svfmt::TokenRole;
    auto roles = [](const std::string& source, TokenRole role) {
        std::string out;
        for (const ItemFacts& f : items(source))
            if (f.role == role)
                out += (out.empty() ? "" : " ") + f.text;
        return out;
    };
    // One operator per item, outside its brackets.
    auto assigns = [&](const std::string& body) { return roles(in_module(body), TokenRole::StatementAssign); };
    CHECK(assigns("assign a = b;\nparameter W = 8, D = 4;\ndefparam u.p = 1;") == "= = =");
    CHECK(assigns("initial begin x = (y == z); m[i += 1] += 2; {a, b} <<= 1; l: c = d; end") == "= += <<= =");
    CHECK(assigns("always_comb case (s)\n  A, B: y = 1;\nendcase") == "=");
    CHECK(assigns("covergroup g; c : coverpoint x { bins b = {1}; option.w = 2; } endgroup") == "= =");
    // What declares, names a linkage, drives no target or compares has none.
    for (const char* body : {"logic a = 1;", "const int c = 1;", "input a = 1;", "typedef enum { A = 1 } e_t;",
                             "import \"DPI-C\" c_f = function void f();", "sub #(.P(1)) u (.a(b));",
                             "clocking cb @(posedge c); input v = top.v; endclocking",
                             "initial begin f(x = 1); q <= d; end", "initial for (i = 0; i < 4; i += 1) f();"}) {
        INFO(body);
        CHECK(assigns(body).empty());
    }
    // One `;` per declaration, past its brackets and while one is open.
    auto ends = [&](const std::string& body) { return roles(in_module(body), TokenRole::DeclarationEnd).size() / 2 + 1; };
    CHECK(ends("logic a;\nint b [2] = '{0, 1}, c;\ninput d;") == 3);
    CHECK(ends("typedef struct packed { logic x; logic y; } s_t;") == 2);
    CHECK(roles(in_module("assign a = b;\nclocking cb @(posedge c); input v; endclocking"),
                TokenRole::DeclarationEnd).empty());

    auto ports = [&](const std::string& list, TokenRole role) { return roles("module m (" + list + ");\nendmodule\n", role); };
    CHECK(ports("(* k *) input a, b, output .c(d), inout wire e, ref f", TokenRole::PortDirection) ==
          "input output inout ref");
    CHECK(ports("bus_if.master a, interface.slave b, my_t c, logic d, input my_t e, `T f", TokenRole::PortTypeName) ==
          "bus_if interface my_t");
    CHECK(ports("a, b", TokenRole::PortTypeName).empty());
    CHECK(roles(in_module("input a;\noutput reg b;\nfunction void f(input c); endfunction"),
                TokenRole::PortDirection) == "input output");

    // The first unpacked dimension of each declarator, not an index in its
    // initializer.
    CHECK(roles(in_module("logic [1:0] a [2][3], b = c[0], d [4] = e[1];"), TokenRole::TrailingDimensionOpen) == "[ [");
}

TEST_CASE("items: an item that declares variables is a Declaration", "[formatter][items]") {
    using svfmt::TokenRole;
    // Both follow from how far the type name reaches (type_name_end()).
    for (const char* body : {"my_if.mp ifp;", "my_if.mp ifp [2];", "base_c #(int)::this_t t;", "a::b::c_t [3:0] d = e;",
                             "mailbox #(item_c) mb;", "my_t a, b;"}) {
        INFO(body);
        const auto v = items(in_module(body));
        const auto first = std::find_if(v.begin(), v.end(), [](const ItemFacts& f) { return f.level == 1; });
        REQUIRE(first != v.end());
        CHECK(first->role == TokenRole::DeclarationStart);
        CHECK(first->kind == ItemKind::Declaration);
    }
    // So a macro the user ended a line with ends its item before either.
    for (const char* next : {"my_t t;", "my_if.mp ifp;", "base_c #(int)::this_t t;"}) {
        INFO(next);
        CHECK(tok(items(in_module("sub `FOO\n" + std::string(next))), "`FOO").role == TokenRole::MacroItemEnd);
    }
    for (const char* body : {"my_if.f(x);", "sub u (a);", "sub #(8) u (a);", "a.b = c;", "p::x = c;"}) {
        INFO(body);
        const auto v = items(in_module("initial begin\n" + std::string(body) + "\nend"));
        const auto first = std::find_if(v.begin(), v.end(), [](const ItemFacts& f) { return f.level == 2; });
        REQUIRE(first != v.end());
        CHECK_FALSE(first->role == TokenRole::DeclarationStart);
        CHECK_FALSE(first->kind == ItemKind::Declaration);
    }
}

TEST_CASE("items: an enum member's value", "[formatter][items]") {
    using svfmt::TokenRole;
    const auto v = items(in_module("typedef enum { A = 1, `M(n = 2), B = (c == 3) } e_t;\nint d = 4;"));
    CHECK(tok(v, "=").role == TokenRole::EnumValueAssign);
    CHECK(tok(v, "=", 1).role == TokenRole::None);
    CHECK(tok(v, "=", 2).role == TokenRole::EnumValueAssign);
    CHECK(tok(v, "=", 3).role != TokenRole::EnumValueAssign);
}

// ---- block_level and in_outer_unit -----------------------------------------

TEST_CASE("items: block_level is the item's level in plain code", "[formatter][items][block-level]") {
    const auto v = items("module m;\nif (A) begin : g\nalways_comb if (a) x = 1; else if (b) y = 2; else z = 3;\n"
                         "end : g\nendmodule\nwire w;\n");
    CHECK(tok(v, "module").block == 0);
    CHECK_FALSE(tok(v, "module").in_unit);
    CHECK(tok(v, "begin").block == 1);
    CHECK(tok(v, "g").block == 2); // past the `begin` of its own item
    CHECK(tok(v, "always_comb").block == 2);
    CHECK(tok(v, "if", 1).block == 3);
    CHECK(tok(v, "x").block == 4);
    CHECK(tok(v, "else").block == 3);
    CHECK(tok(v, "y").block == 4);
    CHECK(tok(v, "else", 1).block == 3);
    CHECK(tok(v, "z").block == 4);
    CHECK(tok(v, "end").block == 1);
    CHECK(tok(v, "g", 1).block == 1);
    CHECK(tok(v, "z").in_unit);
    CHECK(tok(v, "endmodule").block == 0);
    CHECK_FALSE(tok(v, "endmodule").in_unit);
    CHECK_FALSE(tok(v, "wire").in_unit);
}

TEST_CASE("items: block_level in nested units and headers", "[formatter][items][block-level]") {
    const auto v = items("package p;\nclass c;\nint i;\nendclass\nendpackage\n"
                         "module m import q::*; #(int W = 1) (input a);\nendmodule\n");
    CHECK(tok(v, "class").block == 1);
    CHECK(tok(v, "class").in_unit);
    CHECK(tok(v, "int").block == 2);
    CHECK(tok(v, "endclass").block == 1);
    CHECK(tok(v, "endclass").in_unit);
    CHECK(tok(v, "endpackage").block == 0);
    CHECK_FALSE(tok(v, "endpackage").in_unit);
    // A header's `#` and port list stand with its keyword, its `import` one
    // level in, the rest of it past the block it opened.
    CHECK(tok(v, "import").block == 1);
    CHECK_FALSE(tok(v, "import").in_unit);
    CHECK(tok(v, "#").block == 0);
    CHECK_FALSE(tok(v, "#").in_unit);
    CHECK(tok(v, "(").block == 1);
    CHECK(tok(v, "(", 1).block == 0);
    CHECK(tok(v, "m").block == 1);
    CHECK(tok(v, "m").in_unit);
}

TEST_CASE("items: a module header's import is a HeaderImport", "[formatter][items][block-level]") {
    using svfmt::TokenRole;
    const auto v = items("module m import p::*, q::*; import r::a; #(int W = 1) (input a);\nimport s::*;\nendmodule\n"
                         "package k;\nimport p::*;\nimport \"DPI-C\" function void f();\nendpackage\n"
                         "interface i;\nmodport mp (import task t());\nendinterface\n");
    CHECK(tok(v, "import").role == TokenRole::HeaderImport);
    CHECK(tok(v, "import", 1).role == TokenRole::HeaderImport);
    for (int n = 2; n < 5; ++n) {
        INFO(n);
        CHECK(tok(v, "import", n).role == TokenRole::None);
    }
    CHECK(tok(v, "import", 5).role == TokenRole::ModportDirection);
}

TEST_CASE("items: a modport's directions", "[formatter][items]") {
    using svfmt::TokenRole;
    const auto v = items("interface i;\nmodport m (input a, b, .c(d), (* k *) output e, `P(1), clocking cb, export f),\n"
                         "n (inout g);\nendinterface\nmodule t(input h);\nendmodule\n");
    for (const char* direction : {"input", "output", "clocking", "export", "inout"})
        CHECK(tok(v, direction).role == TokenRole::ModportDirection);
    // What goes on with the direction before it has none; a port's is its own.
    CHECK(tok(v, "b").role == TokenRole::None);
    CHECK(tok(v, ".").role == TokenRole::NamedItemDot);
    CHECK(tok(v, "`P").role == TokenRole::None);
    CHECK(tok(v, "input", 1).role == TokenRole::PortDirection);
}

TEST_CASE("items: an instance's named connections", "[formatter][items]") {
    using svfmt::TokenRole;
    const auto v = items("module m;\nsub #(.W(1), .X) u (.a(f(x)), `PORTS .b(2), (* k *) .c(3) .e(7), .d, .*);\n"
                         "sub v (x.f(4), (5));\ncls #(.T(6)) c = new;\nendmodule\n");
    // The token before the first one spelled `text`.
    const auto before = [&](const std::string& text) { return (&tok(v, text) - 1)->role; };
    for (const char* inside : {"1", "f", "2", "3", "7"})
        CHECK(before(inside) == TokenRole::ConnectionOpen);
    for (const char* inside : {"x", "4", "5", "6"})
        CHECK(before(inside) != TokenRole::ConnectionOpen);
    // No comma before the `.` that the parser sees: two chains that exclude
    // each other, and a format-off region that holds it.
    for (const char* list : {"`ifdef A\n.clk\n`endif\n`ifdef B\n.clkb (z)\n`endif\n",
                             ".b\n// verilog_format: off\n,\n// verilog_format: on\n.a (z)",
                             "`PORTS\n`ifdef A\n.b (z)\n`endif\n"}) {
        INFO(list);
        const auto w = items("module m;\nsub u (" + std::string(list) + ");\nendmodule\n");
        CHECK((&tok(w, "z") - 1)->role == TokenRole::ConnectionOpen);
    }
}

TEST_CASE("items: a header import stands one level past its header", "[formatter][items][block-level]") {
    // At both values of the option, nested or not, and after a comment or a
    // format-off region; a comment above it is the header's.
    const std::string src = "module m // c\nimport p::*;\n// own\nimport q::*; (input a);\nmodule n import p::*; (input b);\n"
                            "endmodule\nendmodule\n"
                            "module k\n// verilog_format: off\n// verilog_format: on\nimport p::*; (input a);\nendmodule\n";
    FormatOptions opts;
    const std::string out = "module m // c\n  import p::*;\n  // own\n  import q::*;\n(\n  input a\n);\n"
                            "  module n\n    import p::*;\n  (\n    input b\n  );\n  endmodule\nendmodule\n"
                            "module k\n// verilog_format: off\n// verilog_format: on\n  import p::*;\n(\n  input a\n);\n"
                            "endmodule\n";
    CHECK(format_source(src, opts) == out);
    opts.default_indent_level_inside_outmost_block = 0;
    CHECK(format_source(src, opts) ==
          "module m // c\n  import p::*;\n// own\n  import q::*;\n(\n  input a\n);\n"
          "module n\n  import p::*;\n(\n  input b\n);\nendmodule\nendmodule\n"
          "module k\n// verilog_format: off\n// verilog_format: on\n  import p::*;\n(\n  input a\n);\nendmodule\n");
}

TEST_CASE("items: what stands before a header's keyword moves none of its lines", "[formatter][items][block-level]") {
    const std::string header = "module e import p::*; #(int A = 1) (input x);\n";
    const FormatOptions opts;
    CHECK(format_source("(* k *) " + header + "endmodule\n", opts) ==
          "(* k *)\nmodule e\n  import p::*;\n#(\n  int A = 1\n)(\n  input x\n);\nendmodule\n");
    CHECK(format_source("extern " + header, opts) ==
          "extern module e\n  import p::*;\n#(\n  int A = 1\n)(\n  input x\n);\n");
    // The keyword on a line of its own: they go where that line goes.
    const std::string ports = "      input a\n";
    CHECK(format_source("extern // c\nmodule m // d\n(input a);\n", opts) ==
          "extern // c\n    module m // d\n    (\n" + ports + "    );\n");
    CHECK(format_source("extern // c\nmodule m import p::*; // d\nimport q::*; (input a);\n", opts) ==
          "extern // c\n    module m\n      import p::*; // d\n      import q::*;\n    (\n" + ports + "    );\n");
    CHECK(format_source("extern // c\nmodule m // d\n#(int A = 1) (input a);\n", opts) ==
          "extern // c\n    module m // d\n    #(\n      int A = 1\n    )(\n" + ports + "    );\n");
    // An attribute's line is no line of the item's layout.
    CHECK(format_source("(* k *) // c\nmodule m // d\n(input a);\nendmodule\n", opts) ==
          "(* k *) // c\nmodule m // d\n(\n  input a\n);\nendmodule\n");
    // Any other header past a prefix has the one continuation indent.
    CHECK(format_source("virtual class c // c\n#(int A = 1);\nstatic function int // r\nf();\nendfunction\nendclass\n",
                        opts) ==
          "virtual class c // c\n    #(\n      int A = 1\n    );\n  static function int // r\n      f();\n"
          "  endfunction\nendclass\n");
    CHECK(format_source("module m;\ninitial if (a) begin // c\n: b\nunique case // c\n(s)\ndefault: x = 1;\nendcase\nend\nendmodule\n",
                        opts) ==
          "module m;\n  initial\n    if (a) begin // c\n        : b\n      unique case // c\n          (s)\n"
          "        default: x = 1;\n      endcase\n    end\nendmodule\n");
}

TEST_CASE("items: an extern module's header lines stand as a module's do", "[formatter][items][block-level]") {
    // Comments and all, at both values of the option.
    const std::string header = "module m // t\n// own\nimport p::*;\n// two\nimport q::*;\n// three\n#(int A = 1)\n"
                               "// four\n(input a) // five\n;\n";
    for (const int level : {0, 1}) {
        FormatOptions opts;
        opts.default_indent_level_inside_outmost_block = level;
        const std::string plain = format_source(header + "endmodule\n", opts);
        INFO(plain);
        CHECK("extern " + plain == format_source("extern " + header, opts) + "endmodule\n");
    }
    CHECK(format_source("extern module m\n// own\nimport p::*;\n(input a);\n", FormatOptions{}) ==
          "extern module m\n  // own\n  import p::*;\n(\n  input a\n);\n");
    CHECK(format_source("extern // c\nmodule m\n// own\nimport p::*;\n(input a);\n", FormatOptions{}) ==
          "extern // c\n    module m\n      // own\n      import p::*;\n    (\n      input a\n    );\n");
}

TEST_CASE("items: an extern interface's or program's header is one item too", "[formatter][items][block-level]") {
    // `interface` qualifies an item only before `class`.
    const std::string lines[] = {"\nimport p::*;\n(input a);\n",
                                 "\n// own\nimport p::*;\n// two\nimport q::*;\n// three\n#(int A = 1)\n// four\n"
                                 "(input a) // five\n;\n",
                                 " import p::*; #(int A = 1) (input a);\n", " (input a);\n", " #(int A = 1) (input a);\n",
                                 ";\n"};
    const auto renamed = [](std::string text, const std::string& unit) {
        const size_t at = text.find("module");
        return text.replace(at, 6, unit);
    };
    for (const std::string prefix : {"extern ", "extern // c\n"})
        for (const std::string& line : lines)
            for (const std::string unit : {"interface", "program"}) {
                const std::string source = prefix + "module m" + line;
                INFO(renamed(source, unit));
                CHECK(format_source(renamed(source, unit), FormatOptions{}) ==
                      renamed(format_source(source, FormatOptions{}), unit));
            }
    const auto v = items("extern interface i import p::*; #(int A = 1) (input a);\ninterface class c;\nint x;\nendclass\n"
                         "interface // c\nclass d;\nint y;\nendclass\n");
    CHECK_FALSE(tok(v, "#").starts);
    CHECK_FALSE(tok(v, "(").starts);
    CHECK(tok(v, "interface", 1).starts);
    CHECK_FALSE(tok(v, "class").starts);
    CHECK_FALSE(tok(v, "class", 1).starts);
    CHECK(tok(v, "int", 1).block == 1);
    CHECK(tok(v, "int", 2).block == 1);
    CHECK(tok(v, "endclass").block == 0);
}

TEST_CASE("items: an extern module's header is one item", "[formatter][items]") {
    const auto v = items("extern module m import p::*; import q::b; #(int A = 1) (input a);\nextern interface i;\n");
    CHECK(tok(v, "import").role == svfmt::TokenRole::HeaderImport);
    CHECK_FALSE(tok(v, "import", 1).starts);
    CHECK_FALSE(tok(v, "#").starts);
    CHECK_FALSE(tok(v, "(").starts);
    CHECK(tok(v, "extern", 1).starts);
}

TEST_CASE("items: block_level inside one item", "[formatter][items][block-level]") {
    // A struct in a port list.
    auto v = items("module m (input struct packed { logic a; } p);\nendmodule\n");
    CHECK(tok(v, "{").block == 1);
    CHECK(tok(v, "logic").block == 2);
    CHECK(tok(v, "}").block == 1);
    CHECK(tok(v, "logic").level == 0);
    // `with {` inside a condition, and a brace-less body in it.
    v = items(in_module("initial if (r.randomize() with { if (a) b < 1; c < 2; }) x = 1;"));
    CHECK(tok(v, "{").block == 2);
    CHECK(tok(v, "if", 1).block == 3);
    CHECK(tok(v, "b").block == 4);
    CHECK(tok(v, "c").block == 3);
    CHECK(tok(v, "}").block == 2);
    CHECK(tok(v, "x").block == 3);
    // A block, and a design unit, in a macro's arguments.
    v = items("`M(begin x = 1; end)\n`M(class c; int i; endclass)\nwire w;\n");
    CHECK(tok(v, "begin").block == 0);
    CHECK(tok(v, "x").block == 1);
    CHECK_FALSE(tok(v, "x").in_unit);
    CHECK(tok(v, "end").block == 0);
    CHECK(tok(v, "int").block == 1);
    CHECK(tok(v, "int").in_unit);
    CHECK(tok(v, "endclass").block == 0);
    CHECK_FALSE(tok(v, "endclass").in_unit);
    // One left open there is a block for the items after it.
    v = items(in_module("`M(begin)\nwire w;\n`M(end)\nwire x;"));
    CHECK(tok(v, "wire").block == 2);
    CHECK(tok(v, "wire", 1).block == 1);
}

TEST_CASE("items: block_level after a format-off region that opens a block", "[formatter][items][block-level]") {
    const auto v = items(in_module("initial\n// verilog_format: off\n  begin\n// verilog_format: on\nx = 1;\nend\nwire w;"));
    CHECK(tok(v, "x").block == 2);
    CHECK(tok(v, "end").block == 1);
    CHECK(tok(v, "wire").block == 1);
}

TEST_CASE("items: block_level recovers from broken code", "[formatter][items][block-level]") {
    // An extra `end` closes nothing.
    auto v = items(in_module("end\nwire w;"));
    CHECK(tok(v, "wire").block == 1);
    // `endfunction` closes the `begin` left open in its function.
    v = items(in_module("function f;\nbegin\nx = 1;\nendfunction\nwire w;"));
    CHECK(tok(v, "endfunction").block == 1);
    CHECK(tok(v, "wire").block == 1);
    // `endgroup` closes a function left open in its covergroup.
    v = items(in_module("covergroup g;\nfunction f;\nx = 1;\nendgroup\nwire w;"));
    CHECK(tok(v, "endgroup").block == 1);
    CHECK(tok(v, "wire").block == 1);
    // A block name not written yet takes no token of the next item.
    v = items("class c;\nendclass :\nmodule m;\nwire w;\nendmodule\n");
    CHECK(tok(v, "module").starts);
    CHECK(tok(v, "wire").block == 1);
    CHECK(tok(v, "endmodule").block == 0);
    v = items(in_module("if (A) begin :\nend\nwire w;"));
    CHECK(tok(v, "end").starts);
    CHECK(tok(v, "wire").block == 1);
}

// Format-off regions that leave several block keywords unmatched: each opens
// or closes from where the one before it left off.
const std::vector<std::string>& region_inputs() {
    static const std::string off = "// verilog_format: off\n", on = "// verilog_format: on\n";
    static const std::vector<std::string> inputs = {
        "module m;\ninitial\n" + off + "begin fork\n" + on + "x = 1;\njoin\nend\nwire w;\nendmodule\n",
        "module m;\n" + off + "initial begin if (a) begin\n" + on + "x = 1;\nend\nend\nwire w;\nendmodule\n",
        "module m;\nalways_comb begin\nz = 1;\n" + off + "end\nalways_comb begin\n" + on +
            "x = 1;\nend\nwire w;\nendmodule\n",
        "module m;\nwire a;\n" + off + "endmodule\nmodule n;\n" + on + "wire w;\nendmodule\nmodule k;\nint x;\nendmodule\n",
        "module m;\n" + off + "always_comb begin case (s)\n" + on + "1: x = 1;\nendcase\nend\nwire w;\nendmodule\n",
        "module m;\nalways_comb\nif (a) begin\nz = 1;\n" + off + "end else begin\n" + on +
            "x = 1;\nend\nwire w;\nendmodule\n",
        off + "module m; class c;\n" + on + "int x;\nendclass\nwire w;\nendmodule\n",
    };
    return inputs;
}

TEST_CASE("items: block_level after a region with several unmatched keywords", "[formatter][items][block-level]") {
    const int x_level[] = {3, 3, 2, 1, 4, 3, 2};
    for (size_t k = 0; k < region_inputs().size(); ++k) {
        INFO(region_inputs()[k]);
        const auto v = items(region_inputs()[k]);
        CHECK(tok(v, "x").block == x_level[k]);
        CHECK(tok(v, "x").level == x_level[k]);
        CHECK(tok(v, "w").block == 1);
        CHECK(tok(v, "endmodule").block == 0);
    }
    // The header owns the first block it hides: its `else` follows that one.
    const auto v = items(in_module("initial if (a)\n// verilog_format: off\nbegin fork\n// verilog_format: on\n"
                                   "x = 1;\njoin\nend\nelse y = 1;"));
    CHECK(tok(v, "x").block == 4);
    CHECK(tok(v, "join").block == 3);
    CHECK(tok(v, "end").block == 2);
    CHECK(tok(v, "else").block == 2);
    CHECK(tok(v, "y").block == 3);
}

TEST_CASE("items: block_level inside an item a format-off region opens a block in", "[formatter][items][block-level]") {
    const auto v = items(in_module("`M(a,\n// verilog_format: off\nbegin fork\n// verilog_format: on\nx = 1; join\n"
                                   "// verilog_format: off\nend\n// verilog_format: on\ny)\nwire w;"));
    CHECK(tok(v, "a").block == 1);
    CHECK(tok(v, "x").block == 3);
    CHECK(tok(v, "join").block == 2);
    CHECK(tok(v, "y").block == 1);
    CHECK(tok(v, "wire").block == 1);
}

TEST_CASE("items: an extra closer stops at the subroutine or unit it is in", "[formatter][items][block-level]") {
    auto v = items("module m;\ngenerate begin\nfunction f;\nend\nint x;\nendfunction\nwire w;\nend\nendgenerate\nendmodule\n");
    CHECK(tok(v, "x").block == 4);
    CHECK(tok(v, "endfunction").block == 3);
    CHECK(tok(v, "w").block == 3);
    CHECK(tok(v, "end", 1).block == 2);
    v = items("module m;\ncovergroup g;\nclass c;\nendgroup\nint x;\nendclass\nwire w;\nendgroup\nendmodule\n");
    CHECK(tok(v, "x").block == 3);
    CHECK(tok(v, "endclass").block == 2);
    CHECK(tok(v, "w").block == 2);
}

TEST_CASE("items: a unit end keyword that names no open unit closes the innermost one",
          "[formatter][items][block-level]") {
    auto v = items("interface c;\nwire a;\nendclass\nmodule m;\nwire w;\nendmodule\n");
    CHECK(tok(v, "endclass").block == 0);
    CHECK(tok(v, "module").block == 0);
    CHECK(tok(v, "wire", 1).block == 1);
    CHECK(tok(v, "endmodule").block == 0);
    // What was left open in the unit is closed with it.
    v = items("package p;\nmodule m;\nif (a) begin\nendinterface\nwire w;\nendpackage\n");
    CHECK(tok(v, "endinterface").block == 1);
    CHECK(tok(v, "wire").block == 1);
    CHECK(tok(v, "endpackage").block == 0);
    // One that names an open unit closes that one, whatever is open inside.
    v = items("module m;\nclass c;\nint i;\nendmodule\nwire w;\n");
    CHECK(tok(v, "endmodule").block == 0);
    CHECK(tok(v, "wire").block == 0);
    // The same from a format-off region.
    v = items("interface c;\n// verilog_format: off\nendclass\n// verilog_format: on\nmodule m;\nendmodule\n");
    CHECK(tok(v, "module").block == 0);
}

TEST_CASE("items: a unit end keyword with no unit open stands at the file's level", "[formatter][items][block-level]") {
    // Its opener was not read as one: an unknown macro, a typo, a line of
    // what broken code made a table.  It says nothing about the blocks around
    // it, so it closes none.
    FormatOptions opts;
    const std::string body = "`CLASS_BEGIN(foo)\nint i;\nif (b)\nx = 1;\nendclass : foo\nwire w;\n";
    CHECK(format_source("if (A) begin\n" + body + "end\nwire z;\n", opts) ==
          "if (A) begin\n  `CLASS_BEGIN(foo)\n  int i;\n  if (b)\n    x = 1;\nendclass: foo\n  wire w;\nend\nwire z;\n");
    auto v = items("modul m;\nalways_comb begin\nx = 1;\nend\nendmodule\nmodule n;\nwire w;\nendmodule\n");
    CHECK(tok(v, "endmodule").block == 0);
    CHECK(tok(v, "module").block == 0);
    CHECK(tok(v, "wire").block == 1);
    v = items("read the table):\nclass c;\nint i;\nendclass\nclass d;\nint j;\nendclass : d\nmodule n;\nwire w;\nendmodule\n");
    CHECK(tok(v, "endmodule").block == 0);
    // The brace-less body it stands in ends with it.
    v = items("if (a)\nendmodule\nwire w;\n");
    CHECK(tok(v, "endmodule").block == 0);
    CHECK(tok(v, "wire").block == 0);
    // A configured block macro opened what it ends.
    opts.macros.block_begin_like = {"CLASS_BEGIN"};
    CHECK(format_source("if (A) begin\n" + body + "end\nwire z;\n", opts) ==
          "if (A) begin\n  `CLASS_BEGIN(foo)\n    int i;\n    if (b)\n      x = 1;\n  endclass: foo\n  wire w;\nend\nwire z;\n");
}

TEST_CASE("items: a written end keyword closes the block a macro opened", "[formatter][items][block-level]") {
    // The macro's block lies as the one with its opener written does.
    FormatOptions opts;
    opts.macros.block_begin_like = {"PKG"};
    struct Block {
        std::string opener, body, closer;
    };
    const Block blocks[] = {
        {"begin", "x = 1;", "end"},
        {"begin", "if (a) begin\ny = 1;\nend", "end : l"},
        {"fork", "begin\nx = 1;\nend", "join"},
        {"fork", "x = 1;", "join_any"},
        {"fork", "x = 1;", "join_none"},
        {"case (s)", "", "endcase"},
        {"function f();", "x = 1;", "endfunction"},
        {"task t();", "begin\nx = 1;\nend", "endtask : t"},
        {"covergroup g;", "a: coverpoint b;", "endgroup"},
        {"generate", "if (A) begin\nwire w;\nend", "endgenerate"},
        {"property p;", "a |-> b;", "endproperty"},
        {"clocking cb @(e);", "input a;", "endclocking"},
        {"class c;", "int i;", "endclass"},
    };
    const std::pair<const char*, const char*> around[] = {
        {"class o;\n", "int k;\nendclass\nmodule n;\nwire v;\nendmodule\n"},
        {"module m;\n", "wire w;\nendmodule\nmodule n;\nwire v;\nendmodule\n"},
        {"module m;\ninitial begin\n", "y = 1;\nend\nwire w;\nendmodule\n"},
        {"module m;\nif (A) begin\n", "wire u;\nend\nwire w;\nendmodule\n"},
        {"package p;\nfunction g();\n", "y = 1;\nendfunction\nint k;\nendpackage\n"},
    };
    for (const int level : {0, 1})
        for (const Block& block : blocks)
            for (const auto& [before, after] : around) {
                // `endclass` takes the written class first; see below.
                if (block.closer == "endclass" && std::string(before) == "class o;\n")
                    continue;
                opts.default_indent_level_inside_outmost_block = level;
                const auto text = [&](const std::string& opener) {
                    return before + opener + "\n" + block.body + "\n" + block.closer + "\n" + after;
                };
                std::string expected = format_source(text(block.opener), opts);
                const size_t at = expected.find(block.opener, std::string(before).size());
                REQUIRE(at != std::string::npos);
                expected.replace(at, block.opener.size(), "`PKG(x)");
                INFO(text("`PKG(x)"));
                CHECK(format_source(text("`PKG(x)"), opts) == expected);
            }
    // A unit's end takes the unit's own written opener first, so a macro
    // nobody closed takes no unit's end.
    CHECK(format_source("module m;\n`PKG(x)\nwire a;\nendmodule\nmodule n;\nwire b;\nendmodule\n", FormatOptions(opts)) ==
          "module m;\n  `PKG(x)\n    wire a;\nendmodule\nmodule n;\n  wire b;\nendmodule\n");
    // A written end stands in the statement's column, as after `begin`.
    CHECK(format_source("module m;\ninitial begin\nif (a) `PKG(f)\nx = 1;\nend\ny = 1;\nend\nendmodule\n", opts) ==
          "module m;\n  initial begin\n    if (a)\n      `PKG(f)\n        x = 1;\n    end\n    y = 1;\n  end\nendmodule\n");
}

TEST_CASE("items: a macro opens or closes a block wherever its keyword would", "[formatter][items][block-level]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    opts.macros.block_begin_like = {"PKG"};
    opts.macros.block_end_like = {"EE"};
    const auto stays = [&](const std::string& text) {
        INFO(text);
        CHECK(format_source(text, opts) == text);
    };
    // A block macro's end closes any block but a design unit's.
    stays("class c;\n  function void f();\n    x = 1;\n  `EE\n  int k;\n  `EE\n  int l;\nendclass\n");
    // Case items inside a block macro's block.
    stays("module m;\n  always_comb\n    case (s)\n      `PKG(f)\n        1: x = 1;\n        2: x = 2;\n      `EE\n"
          "      3: x = 3;\n    endcase\nendmodule\n");
    // In a case item's statement, no labels.
    stays("module m;\n  always_comb\n    case (s)\n      1: `PKG(f)\n          x = 1;\n          y = 2;\n        `EE\n"
          "      2: `PKG(f)\n          x = 1;\n      end\n      3: x = 3;\n    endcase\nendmodule\n");
    // A keyword in a macro's argument, matched outside it.
    stays("module m;\n  initial begin\n    `W(begin)\n      x = 1;\n    end\n    if (a) begin\n      x = 1;\n"
          "      `W(end)\n    y = 1;\n    `W(if (a) begin)\n      x = 1;\n      `W(end else begin)\n      x = 2;\n"
          "      `W(end)\n  end\n  `W(function f();)\n    x = 1;\n"
          "  endfunction\n  wire w;\nendmodule\n");
    // The header's own block: its `else` follows.
    stays("module m;\n  initial begin\n    if (a)\n      `W(begin)\n      x = 1;\n    end\n    else\n      y = 1;\n"
          "    assert (c) `W(begin)\n        x = 1;\n    end\n    y = 1;\n  end\nendmodule\n");
    // Whole blocks in an argument, and a typo in other brackets, open none.
    stays("module m;\n  `W(begin x = 1; end)\n  wire w;\nendmodule\n");
    auto v = items(in_module("for (fork genvar i = 0; i < 3; i++) begin\nend\nwire w;"));
    CHECK(tok(v, "wire").block == 1);
}

TEST_CASE("items: a block opened in a macro's argument lies where it would without the macro",
          "[formatter][items][block-level]") {
    FormatOptions opts;
    opts.default_indent_level_inside_outmost_block = 1;
    const auto stays = [&](const std::string& body) {
        const std::string text = "module m;\n" + body + "  wire w;\nendmodule\n";
        INFO(text);
        CHECK(format_source(text, opts) == text);
    };
    // The `else` after an `end` in the same argument keeps the bodies around.
    stays("  always_ff @(posedge c)\n    if (!r) begin\n      x <= 1;\n"
          "      `W(end else begin)\n      x <= 2;\n    end\n");
    stays("  initial\n    case (a)\n      1: if (b) begin\n          x = 1;\n"
          "          `W(end else if (c) begin)\n          x = 2;\n"
          "          `W(end else begin)\n          x = 3;\n        end\n"
          "      2: x = 1;\n    endcase\n");
    // Anything else ends them.
    stays("  initial begin\n    if (a)\n      for (;;) begin\n        x = 1;\n"
          "        `W(end begin)\n      x = 2;\n    end\n  end\n");
    stays("  initial begin\n    fork\n      x = 1;\n      `W(join fork)\n      x = 2;\n    join\n"
          "  end\n");
    // Headers in the argument are levels, `else if` is one of them.
    stays("  initial begin\n    if (a)\n      `W(if (b) begin)\n        x = 1;\n      end\n"
          "      else\n        y = 1;\n    `W(if (a) forever begin)\n        x = 1;\n      end\n"
          "    if (a)\n      x = 1;\n    else\n      `W(if (b) begin)\n      x = 1;\n    end\n  end\n");
}

TEST_CASE("items: an end keyword ends a block macro only as the innermost open block", "[formatter][items][block-level]") {
    // The macro may have written the opener; a `begin` was written, and its
    // `end` closes it.
    FormatOptions opts;
    opts.macros.block_begin_like = {"PKG"};
    CHECK(format_source("`PKG(x)\nif (A) begin\n`UNK_CLASS(foo)\nint i;\nendclass\nwire w;\nend\nwire u;\n", opts) ==
          "`PKG(x)\n  if (A) begin\n    `UNK_CLASS(foo)\n    int i;\nendclass\n    wire w;\n  end\n  wire u;\n");
    // In an open unit too: the macro's block ends, not the unit.
    CHECK(format_source("module m;\n`PKG(x)\nint i;\nendclass\nwire w;\nendmodule\n", opts) ==
          "module m;\n  `PKG(x)\n    int i;\n  endclass\n  wire w;\nendmodule\n");
}

TEST_CASE("items: a statement where a case item's label belongs is a statement", "[formatter][items][block-level]") {
    // No label starts with a statement or block keyword.
    auto v = items(in_module("initial case (s)\n1: x = 1;\nunique case (t)\ndefault: y = 1;\n2: y = 2;\nendcase\n"
                             "3: z = 1;\nendcase\nwire w;"));
    check_start(tok(v, "unique"), ItemKind::BlockHeader, 3, "case");
    check_start(tok(v, "default"), ItemKind::CaseItem, 4, "unique");
    check_start(tok(v, "2"), ItemKind::CaseItem, 4, "unique");
    CHECK(tok(v, "endcase").block == 3);
    check_start(tok(v, "3"), ItemKind::CaseItem, 3, "case");
    CHECK(tok(v, "endcase", 1).block == 2);
    CHECK(tok(v, "wire").block == 1);
    v = items(in_module("initial case (s)\nif (a) begin x = 1; end else y = 1;\n2: z = 2;\nendcase"));
    check_start(tok(v, "if"), ItemKind::BlockHeader, 3, "case");
    check_start(tok(v, "x"), ItemKind::Statement, 4, "if");
    check_start(tok(v, "else"), ItemKind::BlockHeader, 3, "case");
    check_start(tok(v, "2"), ItemKind::CaseItem, 3, "case");
}

// Indents the old scope stack of IndentPass got wrong on code that parses.
TEST_CASE("items: a block a format-off region opens after a brace-less body", "[formatter][items][block-level]") {
    const FormatOptions opts;
    CHECK(format_source("module m;\nalways_comb x = 1;\n// verilog_format: off\ninitial begin\n// verilog_format: on\n"
                        "y = 1;\nend\nwire w;\nendmodule\n",
                        opts) ==
          "module m;\n  always_comb\n    x = 1;\n// verilog_format: off\ninitial begin\n// verilog_format: on\n"
          "    y = 1;\n  end\n  wire w;\nendmodule\n");
    CHECK(format_source("module m;\nalways_comb x = 1;\n// verilog_format: off\ninitial begin fork\n"
                        "// verilog_format: on\ny = 1;\njoin\nend\nendmodule\n",
                        opts) ==
          "module m;\n  always_comb\n    x = 1;\n// verilog_format: off\ninitial begin fork\n// verilog_format: on\n"
          "      y = 1;\n    join\n  end\nendmodule\n");
}

TEST_CASE("items: a unit in a file-level block stands in the block", "[formatter][items][block-level]") {
    // An include fragment.  default_indent_level_inside_outmost_block = 0
    // takes the unit's own level from its body, not the block's.
    FormatOptions opts;
    const std::string src = "if (A) begin\nclass c;\nint i;\nendclass\nwire w;\nend\n";
    CHECK(format_source(src, opts) == "if (A) begin\n  class c;\n    int i;\n  endclass\n  wire w;\nend\n");
    opts.default_indent_level_inside_outmost_block = 0;
    CHECK(format_source(src, opts) == "if (A) begin\n  class c;\n  int i;\n  endclass\n  wire w;\nend\n");
}

// No `;` in the body: the keyword says it is one.
TEST_CASE("items: a struct body holding only macros is a block", "[formatter][items][block-level]") {
    const FormatOptions opts;
    CHECK(format_source("module m;\ntypedef struct packed {\n`FOO(a)\n`BAR(b)\n} t;\nunion {\n`X\n} u;\nendmodule\n", opts) ==
          "module m;\n  typedef struct packed {\n    `FOO(a)\n    `BAR(b)\n  } t;\n  union {\n    `X\n  } u;\nendmodule\n");
    // In a port list, nested, and beside a body with fields.
    CHECK(format_source("module m #(parameter type t = struct packed {\n`F(a)\n}) ();\nendmodule\n", opts) ==
          "module m #(\n  parameter type t = struct packed {\n    `F(a)\n  }\n)();\nendmodule\n");
    CHECK(format_source("struct {\nunion {\n`X\n} u;\nint a;\n} s;\n", opts) ==
          "struct {\n  union {\n    `X\n  } u;\n  int a;\n} s;\n");
    CHECK(format_source("struct {\n// c\n`X\n// d\n} s;\n", opts) == "struct {\n  // c\n  `X\n  // d\n} s;\n");
    // Spaced as any body's braces.
    CHECK(format_source("struct packed { `X } [3:0] a, b;\nstruct {} c;\n", opts) ==
          "struct packed {\n  `X\n} [3:0] a, b;\nstruct {} c;\n");
    const auto v = items("struct {\n`X\n`Y\n} s;\nint i;\n");
    CHECK(tok(v, "`X").block == 1);
    CHECK(tok(v, "`Y").block == 1);
    CHECK(tok(v, "}").block == 0);
    CHECK(tok(v, "int").block == 0);
}

// No `;` in the block: the words before its `{` say it is one.
TEST_CASE("items: a with block or a cross body holding only macros is a block", "[formatter][items][block-level]") {
    const FormatOptions opts;
    const auto in_initial = [](const std::string& s) { return "module m;\ninitial begin\n" + s + "end\nendmodule\n"; };
    // Laid out as the same block with a `;` in it.
    for (const std::string with : {"with", "with (p, q)"}) {
        INFO(with);
        CHECK(format_source(in_initial("void'(x.randomize() " + with + " {`W(a)\n`W(b)});\nint i;\n"), opts) ==
              "module m;\n  initial begin\n    void'(x.randomize() " + with +
                  " {\n      `W(a)\n      `W(b)\n    });\n    int i;\n  end\nendmodule\n");
        CHECK(format_source(in_initial("void'(x.randomize() " + with + " {`W(a) `W(b)});\n"), opts) ==
              "module m;\n  initial begin\n    void'(x.randomize() " + with + " { `W(a) `W(b) });\n  end\nendmodule\n");
        CHECK(format_source(in_initial("x.randomize() " + with + " {\n`W(a)\nif (b) {`W(c)} else {`W(d)}\n};\n"), opts) ==
              "module m;\n  initial begin\n    x.randomize() " + with +
                  " {\n      `W(a)\n      if (b) {\n        `W(c)\n      }\n      else {\n        `W(d)\n      }\n    };\n  end\nendmodule\n");
    }
    // A macro that ends a statement does so in a block with a `;` as well.
    CHECK(format_source(in_initial("void'(x.randomize() with {`W(a)\nb;});\n"), opts) ==
          "module m;\n  initial begin\n    void'(x.randomize() with {\n      `W(a)\n      b;\n    });\n  end\nendmodule\n");
    CHECK(format_source("covergroup g;\nc1: cross a, b {`W(a)}\nc2: cross a, b iff ({a, b} == 1) {\n`W(a)\n`W(b)\n}\n"
                        "coverpoint x;\nendgroup\n", opts) ==
          "covergroup g;\n  c1: cross a, b {\n    `W(a)\n  }\n  c2: cross a, b iff ({a, b} == 1) {\n    `W(a)\n    `W(b)\n  }\n"
          "  coverpoint x;\nendgroup\n");
    CHECK(format_source("covergroup g;\ncross a, `CP {`W(a)}\nendgroup\n", opts) ==
          "covergroup g;\n  cross a, `CP {\n    `W(a)\n  }\nendgroup\n");
    // A macro that ends its statement ends its line, so the block is no one
    // line, as the second run reads it.
    CHECK(format_source(in_initial("void'(x.randomize() with { a == b; `W(a) c -> d; });\n"), opts) ==
          "module m;\n  initial begin\n    void'(x.randomize() with {\n      a == b;\n      `W(a)\n      c -> d;\n    });\n"
          "  end\nendmodule\n");
    // A line the user ended after a nested block ends a statement's too.
    CHECK(format_source(in_initial("void'(x.randomize() with { if (a) { b; }\nc; });\n"), opts) ==
          "module m;\n  initial begin\n    void'(x.randomize() with {\n      if (a) {\n        b;\n      }\n      c;\n    });\n"
          "  end\nendmodule\n");
    // No other `{` after these words opens a block.
    for (const std::string line : {"void'(x.randomize() with {});", "q = {<<8{a with [0 +: 4]}};",
                                   "z = arr.find(i) with ({i, 1} > 2);", "x = {a, b, N {c}};"}) {
        INFO(line);
        CHECK(format_source(in_initial(line + "\n"), opts) == "module m;\n  initial begin\n    " + line + "\n  end\nendmodule\n");
    }
}
