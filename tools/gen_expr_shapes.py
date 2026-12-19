#!/usr/bin/env python3
"""Write a formatter-corpus fixture holding expression shapes the corpus lacks.

Input: the syntax coverage report (`LAZYVERILOG_SYNTAX_COVERAGE_REPORT`,
written by the `[syntax-coverage]` test; the nightly attaches it).  For every
missing parent/child pair whose parent and child are both expressions this
script knows, it writes one statement that puts an expression of the child's
kind into an operand slot of an expression of the parent's kind:

    MultiplyExpression > PowerExpression   ->   y = a ** 2 * z;

The code is synthetic: names and templates only, nothing from the corpus
the report was taken from.  Pairs it has no template for are listed on
stderr and left to hand-written fixtures.

    python tools/gen_expr_shapes.py syntax-coverage.md \
        tests/fixtures/formatter_corpus/w_expr_shapes.sv

The fixture's own pairs (the `// parent > child` comments) are kept, so a
newer report, which no longer lists them as missing, only adds lines.
"""

import re
import sys
import zlib

# One expression of each child kind.  Every one binds at least as tightly
# as the parent slots below need: a pair seen in real code is never a
# looser child in a tighter parent's operand.
CHILD = {
    "IdentifierName": "a",
    "IdentifierSelectName": "a[1]",
    "ScopedName": "w_pkg::K",
    "SystemName": None,  # only as a call's name: `$bits(a)`
    "MemberAccessExpression": "w_s(a).f",  # `s.f` parses as a ScopedName
    "InvocationExpression": "w_f(a)",
    "ParenthesizedExpression": "(a)",
    "IntegerLiteralExpression": "4",
    "IntegerVectorExpression": "5'd3",
    "UnbasedUnsizedLiteralExpression": "'0",
    "RealLiteralExpression": "1.5",
    "TimeLiteralExpression": "1ns",
    "StringLiteralExpression": '"w"',
    "NullLiteralExpression": "null",
    "ConcatenationExpression": "{a, b}",
    "MultipleConcatenationExpression": "{2{a}}",
    "EmptyQueueExpression": "{}",
    "AssignmentPatternExpression": "'{a, b}",
    "CastExpression": "w_t'(a)",
    "SignedCastExpression": "signed'(a)",
    "UnaryMinusExpression": "-a",
    "UnaryLogicalNotExpression": "!a",
    "UnaryBitwiseNotExpression": "~a",
    "UnaryBitwiseAndExpression": "&a",
    "UnaryBitwiseOrExpression": "|a",
    "UnaryBitwiseXorExpression": "^a",
    "UnaryBitwiseNandExpression": "~&a",
    "UnaryBitwiseNorExpression": "~|a",
    "PowerExpression": "a ** 2",
    "MultiplyExpression": "a * b",
    "DivideExpression": "a / b",
    "ModExpression": "a % 4",
    "AddExpression": "a + b",
    "SubtractExpression": "a - b",
    "LogicalShiftLeftExpression": "a << 1",
    "LogicalShiftRightExpression": "a >> 1",
    "LessThanExpression": "a < b",
    "LessThanEqualExpression": "a <= b",
    "GreaterThanExpression": "a > b",
    "GreaterThanEqualExpression": "a >= b",
    "InsideExpression": "a inside {[0 : 3]}",
    "EqualityExpression": "a == b",
    "InequalityExpression": "a != b",
    "CaseEqualityExpression": "a === b",
    "CaseInequalityExpression": "a !== b",
    "WildcardEqualityExpression": "a ==? b",
    "BinaryAndExpression": "a & b",
    "BinaryXorExpression": "a ^ b",
    "BinaryXnorExpression": "a ~^ b",
    "BinaryOrExpression": "a | b",
    "LogicalAndExpression": "a && b",
    "LogicalOrExpression": "a || b",
    "LogicalImplicationExpression": "a -> b",
    "ConditionalExpression": "c ? a : b",
}

# Where `@` stands, the child goes.  "ff" statements go in an always_ff,
# the rest in an always_comb.
BINARY = {
    "PowerExpression": "**", "MultiplyExpression": "*", "DivideExpression": "/",
    "ModExpression": "%", "AddExpression": "+", "SubtractExpression": "-",
    "LogicalShiftLeftExpression": "<<", "LogicalShiftRightExpression": ">>",
    "ArithmeticShiftRightExpression": ">>>", "LessThanExpression": "<",
    "LessThanEqualExpression": "<=", "GreaterThanExpression": ">",
    "GreaterThanEqualExpression": ">=", "EqualityExpression": "==",
    "InequalityExpression": "!=", "CaseEqualityExpression": "===",
    "CaseInequalityExpression": "!==", "BinaryAndExpression": "&",
    "BinaryXorExpression": "^", "BinaryXnorExpression": "~^",
    "BinaryOrExpression": "|", "LogicalAndExpression": "&&",
    "LogicalOrExpression": "||", "LogicalImplicationExpression": "->",
}
UNARY = {
    "UnaryMinusExpression": "-", "UnaryLogicalNotExpression": "!",
    "UnaryBitwiseNotExpression": "~", "UnaryBitwiseAndExpression": "&",
    "UnaryBitwiseOrExpression": "|", "UnaryBitwiseXorExpression": "^",
    "UnaryBitwiseNandExpression": "~&", "UnaryBitwiseNorExpression": "~|",
}
COMPOUND = {
    "AddAssignmentExpression": "+=", "SubtractAssignmentExpression": "-=",
    "AndAssignmentExpression": "&=", "OrAssignmentExpression": "|=",
    "XorAssignmentExpression": "^=",
}
# Where `@` stands, the child goes; `<N>` is a number made from the pair, so
# names stay put when other lines come and go.
# A template's prefix names the scope its line goes in:
#   comb  a statement in an always_comb      ff    in an always_ff
#   decl  a declaration in a function        ret   a return in a function
#   mod   a module item                      cns   a constraint in a class
# `const` marks a constant slot: the child's operands become parameters.
PARENT = {
    "AssignmentExpression": "comb:y = @;",
    "NonblockingAssignmentExpression": "ff:y_q <= @;",
    "TimingControlExpression": "ff:y_q <= #1 @;",
    "ParenthesizedExpression": "comb:y = (@);",
    "ConditionalExpression": "comb:y = c ? @ : b;",
    "ConcatenationExpression": "comb:y = {@, b};",
    "MultipleConcatenationExpression": "comb:const:y = {@{a}};",  # the count
    "BitSelect": "comb:y = a[@];",
    "SimpleRangeSelect": "comb:const:y = a[@ : 0];",
    "AscendingRangeSelect": "comb:y = a[@ +: 2];",
    "DescendingRangeSelect": "comb:y = a[@ -: 2];",
    "InsideExpression": "comb:y = @ inside {[0 : 3]};",
    "ValueRangeExpression": "comb:y = a inside {[@ : 3]};",
    "StreamExpression": "comb:y = {<<8{@}};",
    # Contexts that hold an expression.
    "ConditionalPattern": "comb:if (@) y = a;",
    "SimpleSequenceExpr": "comb:y = w_f(@);",
    "CaseStatement": "comb:case (@) default: y = a; endcase",
    "StandardCaseItem": "comb:const:case (a) @: y = b; default: y = z; endcase",
    "SimpleAssignmentPattern": "comb:s = '{@, 0};",
    "AssignmentPatternItem": "comb:s = '{f: @, default: 0};",
    "EqualsValueClause": "decl:logic [31:0] v<N> = @;",
    "ReturnStatement": "ret:return @;",
    "DelayControl": "ff:y_q <= #@ a;",
    "NamedParamAssignment": "mod:const:w_sub #(.W(@)) u_named<N> ();",
    "OrderedParamAssignment": "mod:const:w_sub #(@) u_ordered<N> ();",
    "IfGenerate": "mod:const:if (@) begin : g_if<N>\n  end",
    "ExpressionConstraint": "cns:constraint c_<N> { @; }",
}
for kind, op in BINARY.items():
    PARENT[kind] = "comb:y = @ " + op + " z;"
for kind, op in UNARY.items():
    PARENT[kind] = "comb:y = " + op + "@;"
for kind, op in COMPOUND.items():
    PARENT[kind] = "comb:y " + op + " @;"

# A cast's type.
TYPE_CHILD = {"BitType": "bit", "IntType": "int", "LogicType": "logic", "ByteType": "byte",
              "ShortIntType": "shortint", "LongIntType": "longint", "IntegerType": "integer"}
PARENT_CAST = "comb:y = @'(a);"

CONSTANT = {"a": "P", "b": "Q", "c": "R", "z": "P"}
# Some children need a target of their own type.
TARGET = {"EmptyQueueExpression": "q", "NullLiteralExpression": "h", "AssignmentPatternExpression": "s"}
# Children that are no constant, or no value at all, where one is needed.
NOT_CONSTANT = {"MemberAccessExpression", "NullLiteralExpression", "EmptyQueueExpression",
                "AssignmentPatternExpression", "TimeLiteralExpression", "RealLiteralExpression"}
NOT_VALUE = {"EmptyQueueExpression", "NullLiteralExpression", "AssignmentPatternExpression"}

# A unary operator takes only a primary; the rest would bind the operator
# to their first operand instead.
PRIMARY = {
    "IdentifierName", "IdentifierSelectName", "ScopedName", "MemberAccessExpression",
    "InvocationExpression", "ParenthesizedExpression", "IntegerLiteralExpression",
    "IntegerVectorExpression", "UnbasedUnsizedLiteralExpression", "RealLiteralExpression",
    "ConcatenationExpression", "MultipleConcatenationExpression", "CastExpression",
    "SignedCastExpression",
}


def line_for(parent, child, n):
    if parent == "CastExpression" and child in TYPE_CHILD:
        tmpl, text = PARENT_CAST, TYPE_CHILD[child]
    else:
        tmpl, text = PARENT.get(parent), CHILD.get(child)
    if not tmpl or not text or (parent in UNARY and child not in PRIMARY):
        return None
    scope, _, body = tmpl.partition(":")
    constant = body.startswith("const:")
    if constant:
        body = body[len("const:"):]
        if child in NOT_CONSTANT:
            return None
        text = re.sub(r"\b[abcz]\b", lambda m: CONSTANT[m[0]], text)
    if child in NOT_VALUE and body not in ("y = @;", "y_q <= @;"):
        return None
    if child in TARGET and body.startswith("y"):
        body = TARGET[child] + body[body.index(" "):]
    if parent == "BitSelect" and child == "StringLiteralExpression":
        body = body.replace("a[", "m[")  # a string indexes an associative array
    return scope, body.replace("<N>", n).replace("@", text)


def main():
    report, fixture = sys.argv[1], sys.argv[2]
    rows = {}
    for line in open(report, encoding="utf-8"):
        m = re.match(r"\| (\d+) \| (\w+) \| (\w+) \|", line)
        if m:
            rows[(m[2], m[3])] = int(m[1])
    try:
        for line in open(fixture, encoding="utf-8"):
            m = re.search(r"// (\w+) > (\w+)$", line.rstrip())
            if m:
                rows.setdefault((m[1], m[2]), 0)
    except FileNotFoundError:
        pass
    scopes = {k: [] for k in ("comb", "ff", "decl", "ret", "mod", "cns")}
    skipped = []
    for (parent, child), count in sorted(rows.items()):
        got = line_for(parent, child, format(zlib.crc32(f"{parent}>{child}".encode()), "08x"))
        if not got:
            if parent in PARENT or child in CHILD:
                skipped.append(f"{count} {parent} > {child}")
            continue
        scope, stmt = got
        scopes[scope].append((stmt, f"// {parent} > {child}"))

    def block(indent, items):
        out = []
        for stmt, tag in items:
            first, *rest = stmt.split("\n")
            out.append(f"{indent}{first:<40}{tag}")
            out.extend(indent + r for r in rest)
        return "\n".join(out) + "\n"

    out = open(fixture, "w", encoding="utf-8", newline="\n")
    out.write("// Generated by tools/gen_expr_shapes.py from the nightly syntax coverage\n"
              "// report: one shape per line, the parent > child it adds.\n"
              "// Synthetic code; regenerate rather than edit.\n"
              "package w_pkg;\n  localparam int K = 4;\n  class w_c;\n  endclass\nendpackage\n\n"
              "module w_sub #(\n  parameter int W = 1\n);\nendmodule\n\n"
              "module w_expr_shapes (\n  input  logic        clk,\n"
              "  input  logic [31:0] a,\n  input  logic [31:0] b,\n"
              "  input  logic        c,\n  input  logic [31:0] z,\n"
              "  output logic [31:0] y,\n  output logic [31:0] y_q\n);\n"
              "  localparam int P = 8;\n  localparam int Q = 2;\n  localparam bit R = 1'b1;\n"
              "  typedef logic [31:0] w_t;\n"
              "  typedef struct packed {\n    logic [31:0] f;\n    logic [31:0] g;\n  } s_t;\n"
              "  s_t s;\n  int q[$];\n  logic [31:0] m[string];\n  w_pkg::w_c h;\n\n"
              "  function automatic logic [31:0] w_f(logic [31:0] v);\n    return v;\n  endfunction\n\n"
              "  function automatic s_t w_s(logic [31:0] v);\n    return '{f: v, g: v};\n  endfunction\n")
    if scopes["decl"]:
        out.write("\n  function automatic logic [31:0] w_decl();\n" + block("    ", scopes["decl"]) +
                  "    return 0;\n  endfunction\n")
    if scopes["ret"]:
        out.write("\n  function automatic logic [31:0] w_ret();\n" + block("    ", scopes["ret"]) +
                  "  endfunction\n")
    if scopes["cns"]:
        out.write("\n  class w_rand;\n    rand logic [31:0] a;\n    rand logic [31:0] b;\n"
                  "    rand bit c;\n    rand logic [31:0] z;\n" + block("    ", scopes["cns"]) +
                  "  endclass\n")
    if scopes["mod"]:
        out.write("\n" + block("  ", scopes["mod"]))
    if scopes["comb"]:
        out.write("\n  always_comb begin\n" + block("    ", scopes["comb"]) + "  end\n")
    if scopes["ff"]:
        out.write("\n  always_ff @(posedge clk) begin\n" + block("    ", scopes["ff"]) + "  end\n")
    out.write("endmodule\n")
    out.close()
    for s in skipped:
        print("no template:", s, file=sys.stderr)
    print(f"{sum(len(v) for v in scopes.values())} shapes written, {len(skipped)} left", file=sys.stderr)


if __name__ == "__main__":
    main()
