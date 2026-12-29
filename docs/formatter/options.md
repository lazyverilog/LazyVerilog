# Formatter Options

All options live under `[format]` in `lazyverilog.toml`. The formatter never changes anything but
whitespace; if a safety check fails, the edit is dropped and a warning is shown.

Every `align` option has an `align_adaptive` companion: when `true`, the columns stand at the minimum widths
instead of after the widest field in the group, and a longer field moves only the columns it runs into.

---

## Top-level options

### `indent_size`

Number of spaces per indentation level.

Default: `2`.

```toml
[format]
indent_size = 4
```

```systemverilog
// indent_size = 2
module m_top;
  logic a;
endmodule

// indent_size = 4
module m_top;
    logic a;
endmodule
```

---

### `blank_lines_between_items`

Number of blank lines kept wherever the source has at least one. `0` removes them. A gap that has no
blank line is never given one. Blank lines inside parentheses or braces (a port list, a
concatenation) are always removed, whatever this value is. After a blank line kept inside a statement
(`x = a ?`, blank, `b : c;`), the statement goes on as after any other line break. Range 0 to 100.

```toml
[format]
blank_lines_between_items = 1
```

```systemverilog
// source: three blank lines between the assigns
// blank_lines_between_items = 1
assign a = b;

assign c = d;

// blank_lines_between_items = 0
assign a = b;
assign c = d;
```

---

### `default_indent_level_inside_outmost_block`

Indent levels to add inside the outermost design unit, `0` or `1` (other values are rejected with a
warning and the default `1` is used): `module`, `macromodule`, `interface`, `package`, `program`, `class`, `checker`, `primitive`, or `config`. Set to `0` to keep its body at column 0. A unit nested inside another (a `class` in a `package`) always indents its body.

```toml
[format]
default_indent_level_inside_outmost_block = 1
```

```systemverilog
// default_indent_level_inside_outmost_block = 1
module m_top;
  logic a;
endmodule

// default_indent_level_inside_outmost_block = 0
module m_top;
logic a;
endmodule
```

---

### `tab_align`

When `true`, every alignment column stands on a tab column: a multiple of `indent_size`, counted from the
left margin. It holds for statements, ports, declarations, instances, enums and modports, whatever sets the
column: the widest text of the group, a minimum width, or with `align_adaptive` the line's own text. A `,`,
`;` or `)` that ends a section stands on one, too; the `;` of a statement and the end of a last port without
a `,` close no section, nor does a `,` that the aligners do not place: the one after a connection
(`.clk_i,`, `.a (b),`) and the one between names that share a line. Text that ends on a tab column has its `,` right there, with no blank.

Default: `false`.

```toml
[format]
tab_align = true
indent_size = 4

# the example below also uses
[format.port_declaration]
align = true
align_adaptive = false
section1_min_width = 1
section2_min_width = 1
section3_min_width = 1
section4_min_width = 1
section5_min_width = 0
```

```systemverilog
// tab_align = false, indent_size = 4
    input  logic [7:0] data ,
    output logic       valid

// tab_align = true, indent_size = 4
    input   logic   [7:0]   data    ,
    output  logic           valid

// tab_align = true, indent_size = 4, align_adaptive = true
    input   logic   [7:0]   data,
    output  logic   valid
```

With the default port widths (`12`, already a multiple of 4) the two settings give the same output.

---

### `column_limit`

The widest a line may be, indentation included. A line that would pass it is broken the way
[clang-format](https://clang.llvm.org/docs/ClangFormatStyleOptions.html#columnlimit) breaks C++: the
formatter tries the places where the statement can break and takes the layout with the lowest cost.
Each column past the limit costs far more than any line break, a break inside a tighter-binding
expression costs more than one at a looser place, and more lines cost more than fewer. The limit is a
column, so a statement nested four levels deep breaks at the same column as one at the top level.

The default, `0`, is no limit: nothing breaks for length and alignment never gives way, as with
clang-format's `ColumnLimit: 0`. Set a width to turn it on.

```toml
[format]
column_limit = 40   # default 0: no limit
```

A statement can break after a binary operator or `=`, after an `or` or `,` between the events of an `@( )`,
before `?` and `:`, and inside a bracketed list:
a call's arguments, a concatenation `{...}`, a pattern `'{...}`, a parameter list, a function's formals.
A macro's arguments are a call's, as clang-format reads an unknown macro call: they break the same
way, inside them too (`` `FOO(a + b, `` / `c)` and a `#(...)` in an argument). Two kinds of macro
arguments break only at the macro's own `(`, `,` and `)`: those of a
[`whitespace_sensitive`](macros.md) macro, and arguments that hold statements (a `;` in them
outside a nested parenthesis: `` `M(a = 1; b = 0;) ``, `` `M(x, if (c) { a == 1; }) ``). The `;` in a
block that is a whole argument (`` `uvm_do_with(req, { a == 1; }) ``) or follows `with`
(`` `M(r.randomize() with { a == 1; }) ``) are the block's own and do not count.

```systemverilog
// column_limit = 40
  assign ready = valid_a && valid_b &&
                 !stall_pipeline;
  assign result = select
                      ? first_operand
                      : second_operand;
  localparam int unsigned DEPTH =
      ALPHA_VALUE + BETA_VALUE;
```

A list that breaks keeps its items one per line, or starts them on the line after its opener. A call
follows [`[format.function_call].layout`](#layout). A concatenation or pattern puts its first item
after the brace; when that costs more, it breaks right after the brace instead and closes after the
last item.

```systemverilog
// column_limit = 40
  assign d = {first_word,
              second_word,
              third_word};
  assign cfg = {
             unsigned_x(CVA6ConfigXlen),
             unsigned_x(64),
             bit_x(0),
             bit_x(1)};
```

A case item stays `labels: statement` on one line only when the whole statement fits there; else
the statement goes on a line of its own, one indent in from the labels (clang-format's
`AllowShortCaseLabelsOnASingleLine: true`), and breaks there if it still does not fit. A statement
that owns a body (`if`, `for`, `while`) never fits on one line, and neither does one with a `//`
comment inside; `default` with no `:` is a label like `default:`. A `begin` stays after the labels.
Labels that do not fit on the line, through the `:` (and a `begin` after it), take one line
each at the item's column, the `:` after the last; the statement rule then applies on that line.
A `//` comment, a comment on its own line or a directive between two labels breaks them all, one per
line, and so does, with no limit, a break you write there. An attribute before the statement
(`L: (* full_case *) case (s)`) changes none of this.

```systemverilog
// column_limit = 60
      CSR_MCYCLE, CSR_MINSTRET, CSR_MHPMCOUNTER3:
        csr_rdata_int = mhpmcounter_q[csr_addr_i[4:0]];
      CSR_A: x = y;
      CSR_B:
        if (valid_q)
          x = z;
```

Port lists, instance port connections, modport lists, `enum` bodies and constraint bodies are laid
out by their own options, at any line width.

A constraint block inside parentheses (`assert (r.randomize() with { a < 1; b > 2; })`) is laid
out as clang-format lays out a lambda in a call. With a limit, a block of more than one constraint,
or of one that takes several lines (an `if`, a `foreach`, a nested block), breaks one constraint per
line with the `}` on its own line; a block of one constraint stays on its line unless that line,
`)` and `;` after the `}` included, still runs past the limit once the rest of the statement is
broken. With no limit, it breaks only if you ended a line right after its `{`, after one of its own
constraints' `;` or before its `}`; a line you broke elsewhere inside it (in the middle of a
constraint) does not break it. Either way a block breaks that holds a broken block, a `//` comment, a
comment on its own line or a directive. A broken block's `}` stands at the indent of the line the block opens on (in an `if` condition, after the
`(`), its constraints one indent in, laid out as outside parentheses. A block written inside a
macro argument that holds statements (`` `DV_CHECK_RANDOMIZE_WITH_FATAL(x, a < 1; if (c) { b < 2; }) ``)
is text of that argument and stays on its line with it; a block that is the whole argument
(`` `uvm_do_with(req, { a < 1; b < 2; }) ``), or follows `with` in one, is laid out as above.

A line can stay past the limit: a name or string that is itself too long has no place to break, and
[`break_policy = "never"`](#break-policy), [`whitespace_sensitive`](macros.md) macro arguments and
macro arguments that hold statements rule some breaks out. When no layout fits, the formatter may
still break a line, to leave fewer columns past the limit.

#### What counts toward the width

Everything printed on the line counts, the closing `;` and a trailing `//` comment included. The
formatter never changes or re-wraps comment text, so a long comment breaks the code in front of it
(as clang-format does with `ReflowComments: false`).

```systemverilog
// column_limit = 31: the line ends at column 31
    sum(.i_a(i_a2), .i_b(i_b));

// column_limit = 30: the `;` does not fit
    sum(
      .i_a(i_a2),
      .i_b(i_b)
    );

// column_limit = 30: the code fits, the comment does not
  assign a = bbbbbbbb +
             cc; // why this matters
```

A line can end before a one-line `/* */` that stands between an operator and its operand, so a long
comment goes to the next line with the operand:

```systemverilog
// column_limit = 60
    total = first_operand_value +
            second_operand_value /* c */ +
            /* a much longer note here */ third_operand;
```

Widths are counted in columns as a monospace editor shows them, not in bytes: a Hangul, CJK or
fullwidth character takes two columns and a combining mark none. Aligned columns are counted the same
way, so a column after a string of Hangul lines up on screen.

#### Without a limit

With `column_limit = 0` nothing breaks for length, and the line breaks you wrote that clang-format
keeps are kept.

| Your line break | Result |
|-----------------|--------|
| after a binary operator (`a &&`, `req \|->`) | kept |
| after an `or` or `,` between the events of an `@( )` | kept |
| after `=` or `<=` | kept |
| before `?` or `:` | kept |
| before a binary operator (`&& b`) | joined |
| right after a list's `(`, `{` or `'{` | kept, the items start on the next line |
| right after a `{` or `'{` that starts an item of another list (`f({`, `f(c, {`) | joined |
| inside a list, at one of its commas | the list breaks, one item per line |
| before a list's closing `)` | the list breaks, one item per line; joined when the list hangs (a concatenation, a pattern, a call with `layout = "hanging"`) |
| inside an item of a list (`f({a,` / `b})`, `f(a +` / `b)`) | the list stays on its line, unless items follow that item: then it breaks, one item per line |
| inside a list, within an item that follows another item on its line (`foo(a, b +` / `c)`) | joined |

```systemverilog
// input
assign ready = valid_a &&
valid_b;
assign r = select
? aaa
: bbb;
assign s = valid_a
&& valid_b;
initial begin
foo(aaa,
bbb, ccc);
z = {
a, b};
end

// output
  assign ready = valid_a &&
                 valid_b;
  assign r = select
                 ? aaa
                 : bbb;
  assign s = valid_a && valid_b;
  initial begin
    foo(
      aaa,
      bbb,
      ccc
    );
    z = {
        a, b};
  end
```

A line break after a `//` comment or around a preprocessor directive always stays, with or without a
limit. With a limit, a list with such a break inside breaks one item per line, as one too long for the
limit does, even when the break is in its last or only item (clang-format counts it as a line past the
limit):

```systemverilog
// column_limit = 100, [format.function_call] layout = "hanging"
    x = foo(aaa,
            bbb,
            g(x, // c
              y));
```

#### Alignment

Alignment never breaks a line. Lines are broken first, as if nothing were aligned; then a line that
alignment would push past `column_limit` leaves its group and is printed unaligned, and the lines before
and after it align as two groups. Lines that would not fit even in a group of their own leave first, then the
widest one, so the others may still fit. A line
that is past the limit even unaligned leaves too. A trailing `//` comment does not count toward the
width here, unlike when lines are broken.

```systemverilog
// column_limit = 100; [format.var_declaration] align = true, section1..4_min_width = 0
logic  [7:0] a   = 8'd5                                            ;
logic        bb  = 1'b0                                            ;
string       s   = "a string literal long enough to pass the limit";
int          cnt = 0                                               ;

// column_limit = 60: the `string` line leaves; the two above still align
logic [7:0] a  = 8'd5;
logic       bb = 1'b0;
string s = "a string literal long enough to pass the limit";
int cnt = 0;
```

It replaces `[format.function_call].line_length` and `[format.function_declaration].line_length`.
Those keys are no longer read: a config that still sets one gets a warning naming `column_limit`.

---


### `log_path`

A directory for the formatter's per-pass debug logs, for reporting a formatter bug. Empty (the default)
writes nothing. A relative path is relative to the working directory of the server or
`lazyverilog-fmt` process, not to `lazyverilog.toml`. The directory is created when needed, and every
format, including format-on-save, writes to it, so leave it empty in normal use.

```toml
[format]
log_path = "/tmp/lazyverilog-fmt-log"
```

---

### `enable_format_on_save`

When `true`, the server formats the whole document on save. It does not stop other save-time
generators such as `[autoarg].autoarg_on_save`.

Saving goes through LSP `textDocument/willSaveWaitUntil`, which the Neovim plugin and the VS Code
extension both send on every save, so no editor-side setting such as `editor.formatOnSave` is
needed. This option only controls saving: an explicit "Format Document" (`:Format`,
`vim.lsp.buf.format()`, `Shift+Alt+F`) always formats, whatever it is set to.

Default: `false`.

```toml
[format]
enable_format_on_save = true
```

---

### `format_off_comment_pattern` / `format_on_comment_pattern`

Regex patterns used to detect line comments that disable and re-enable formatting.
The regex is matched against the comment token text, for example `// verilog_format: off`.

The syntax is ECMAScript as [Boost.Regex](https://www.boost.org/doc/libs/release/libs/regex/doc/html/boost_regex/syntax/perl_syntax.html)
reads it, ignoring case. A pattern that is not valid, or that takes too long to match a comment, is
looked for as plain text.

Default: the two patterns shown below.

```toml
[format]
format_off_comment_pattern = '//\s*verilog[-_]format\s*:\s*off\b'
format_on_comment_pattern = '//\s*verilog[-_]format\s*:\s*on\b'
```

```systemverilog
// verilog_format: off
assign   a=b;      // preserved verbatim
// verilog_format: on
assign a = b;      // formatted normally
```

---

## `[format.spacing]`

Controls whitespace around operators, keywords, and delimiters.

### `control_keyword_space`

Insert a space between control keywords (`if`, `for`, `while`, etc.) and the opening parenthesis.

Default: `true`.

```toml
[format.spacing]
control_keyword_space = true
```

```systemverilog
// control_keyword_space = true
if (a) begin

// control_keyword_space = false
if(a) begin
```

---

### `space_inside_parens`

Insert spaces inside every kind of ordinary parentheses: expressions, control statements, calls, declarations and
instances. Empty parentheses stay `()`. To pad only calls or only instance connections, leave this `false` and use
`[format.function_call].space_inside_paren` or `[format.instance].space_inside_paren`.

Default: `false`.

```toml
[format.spacing]
space_inside_parens = false
```

```systemverilog
// space_inside_parens = false
assign a = foo(bar);

// space_inside_parens = true
assign a = foo( bar );
```

---

### `space_inside_dimension_brackets`

Insert spaces inside dimension brackets `[ ]`.

Default: `false`.

```toml
[format.spacing]
space_inside_dimension_brackets = false
```

```systemverilog
// space_inside_dimension_brackets = false
logic [7:0] data;

// space_inside_dimension_brackets = true
logic [ 7:0 ] data;
```

---

### `binary_operator_spacing`

Controls spaces around binary operators (`+`, `-`, `*`, `==`, etc.) outside dimension brackets.

Values: `"none"` | `"before"` | `"after"` | `"both"`

Default: `"both"`.

```toml
[format.spacing]
binary_operator_spacing = "both"
```

```systemverilog
// "both"
assign c = a + b;
// "none"
assign c = a+b;
// "before"
assign c = a +b;
// "after"
assign c = a+ b;
```

---

### `dimension_binary_operator_spacing`

Controls spaces around binary operators **inside** dimension brackets `[...]`.

Values: `"none"` | `"before"` | `"after"` | `"both"`

Default: `"none"`.

```toml
[format.spacing]
dimension_binary_operator_spacing = "none"
```

```systemverilog
// "none"
logic [WIDTH-1:0] data;
// "both"
logic [WIDTH - 1:0] data;
```

---

### `semicolon_spacing`

Controls spaces around semicolons in `for`-loop headers.

Values: `"none"` | `"before"` | `"after"` | `"both"`

Default: `"after"`.

```toml
[format.spacing]
semicolon_spacing = "after"
```

```systemverilog
// "after"
for (int i = 0; i < 8; i++)
// "both"
for (int i = 0 ; i < 8 ; i++)
// "none"
for (int i = 0;i < 8;i++)
```

---

### `range_colon_spacing`

Controls spaces around the colon in range expressions inside `[...]`.

Values: `"none"` | `"before"` | `"after"` | `"both"`

Default: `"none"`.

```toml
[format.spacing]
range_colon_spacing = "none"
```

```systemverilog
// "none"
logic [7:0] data;
// "both"
logic [7 : 0] data;
```

It also spaces the colons of a min:typ:max triple (`#(1:2:3)`, a specify path delay
`= (1:2:3)`), which is one value rather than a ternary.

This option only affects ranges. A case item's colon is not configurable: it is
always written `label: statement`, whether the label is a literal, an
identifier, a macro, or `default`.

```systemverilog
case (op)
    `NOP: y = 0;
    4'hc4: y = 1;
    ST_IDLE: y = 2;
    default: y = 3;
endcase
```

Nor is the colon after a key of an assignment pattern, which is always written
`key: value`. A conditional's colon keeps its blanks, and an escaped key keeps
the blank that ends its name (`\key : value`).

```systemverilog
cfg = '{mode: A, size: wide ? 8 : 4, default: 0};
```

---

### `indexed_part_select_spacing`

Controls spaces around indexed part-select operators `+:` and `-:`.

Values: `"none"` | `"before"` | `"after"` | `"both"`

Default: `"both"`.

```toml
[format.spacing]
indexed_part_select_spacing = "both"
```

```systemverilog
// "both"
data[offset +: WIDTH]
// "none"
data[offset+:WIDTH]
```

---

### `procedural_event_control_at_spacing`

Controls spaces around `@` in procedural event control (`always @(...)`).

The space *before* `@` follows this option only after a keyword.  An intra-assignment event
takes the assignment operator's spacing (`q <= @(posedge clk) d;`), and an `@` after a control's
`)` or a delay (`wait (a) @(e)`, `#5 @(e)`) is always separated from it.  So is an `@` after the
name a clocking block or covergroup declares (`clocking cb @(posedge clk);`,
`covergroup cg @(posedge clk);`), and one after a case item's or a
statement's label (`A: @(posedge clk) y = 1;`).

Values: `"none"` | `"before"` | `"after"` | `"both"`

Default: `"before"`.

```toml
[format.spacing]
procedural_event_control_at_spacing = "before"
```

```systemverilog
// "before"
always @(posedge clk)
// "after"
always@ (posedge clk)
// "both"
always @ (posedge clk)
// "none"
always@(posedge clk)
```

---

### `space_inside_event_control_parens`

Insert spaces inside event control parentheses `@(...)`.

Default: `false`.

```toml
[format.spacing]
space_inside_event_control_parens = false
```

```systemverilog
// false
always @(posedge clk)
// true
always @( posedge clk )
```

---

### `assignment_operator_spacing`

Controls spaces around assignment operators `=` and `<=`.

Values: `"none"` | `"before"` | `"after"` | `"both"`

Default: `"both"`.

```toml
[format.spacing]
assignment_operator_spacing = "both"
```

```systemverilog
// "both"
assign a = b;
q <= d;
// "none"
assign a=b;
q<=d;
```

---

## `[format.statement]`

Controls formatting of consecutive assignment statements.

### `align`

Align `=` and `<=` operators across consecutive assignment lines.
Declarations are not statements: `int a = 1;` and its qualified forms
(`const`, `automatic`, `static`, `var`, `rand`, `local`, `protected`) are aligned by
[`[format.var_declaration]`](#format-var-declaration); `parameter`/`localparam`
lines are aligned here. A `<=` that compares (`size <= 8;` in a constraint) is not
an assignment and is not aligned.

A label, a statement's (`l1: x = 1;`, `@(e) l1: x = 1;`) or a case item's
(`1: x = 1;`), is a prefix of the line, as `assign` is: the statement joins the
group, and `lhs_min_width` counts from the target after the label. A scoped target (`pkg::x = 1;`, `local::x = 1;`)
joins the group too. A declaration the formatter
reads as the rest of the statement before it is not aligned as a declaration:
after a macro with no `;` and a line break (`` x = `FOO `` then
`logic y = 1;`), `logic y = 1;` is not aligned by
[`[format.var_declaration]`](#format-var-declaration). List the macro in
`statement_like` under [`[format.macros]`](#format-macros) and the declaration
after it is aligned.

Default: `false`.

```toml
[format.statement]
align = true
```

```systemverilog
// align = true
a      = 1;
data   = 2;
result = 3;

// align = false
a = 1;
data = 2;
result = 3;
```

---

### `align_adaptive`

When `true`, the operators line up at `lhs_min_width` and a longer left-hand side widens only its own
line, which keeps one space before its operator. When `false`, all consecutive lines in a group share the
column of the widest left-hand side. A comment line, a `// verilog_format: off` region, a directive line and
the later lines of a statement broken over lines end the group.

Default: `false`.

```toml
[format.statement]
align_adaptive = false
```

```systemverilog
// align = true
// align_adaptive = false
a              = 1;
data           = 2;
result         = 3;
very_long_text = 4;

// align = true
// align_adaptive = true
// lhs_min_width = 6
a      = 1;
data   = 2;
result = 3;
very_long_text = 4;
```

---

### `lhs_min_width`

Minimum character width of the left-hand side field when `align` is `true`.

Default: `1`.

```toml
[format.statement]
lhs_min_width = 6
```

```systemverilog
// lhs_min_width = 6
a      = 1;
data   = 2;

// lhs_min_width = 1
a    = 1;
data = 2;
```

---

### `begin_newline`

When `true`, block openers are placed on a new line. When `false`, they stay on the line
that introduces them. This applies to `begin`, `fork`, and every brace that opens a block:
constraint and coverage braces, and the body brace of a `struct` or `union`.

An `enum` brace is not moved: it holds a list of names, not a block of declarations.

Default: `false`.

```toml
[format.statement]
begin_newline = false
```

```systemverilog
// begin_newline = false
if (a) begin
  ...
end

constraint c {
  if (a) {
    x == 1;
  }
}

// begin_newline = true
if (a)
begin
  ...
end

constraint c
{
  if (a)
  {
    x == 1;
  }
}

typedef struct packed
{
  logic a;
} s_t;

typedef enum logic {
  A,
  B
} e_t;
```

---

### `wrap_end_else_clauses`

When `true` (the default), `else` after `end` or `}` is placed on a new line. When `false`,
`end else` or `} else` stays on the same line.

An `else` that follows a labelled `end : name`, or a comment after `end`, starts a new line under
either value.

```toml
[format.statement]
wrap_end_else_clauses = true
```

```systemverilog
// wrap_end_else_clauses = true
end
else begin
  ...
end

}
else {
  ...
}

// wrap_end_else_clauses = false
end else begin
  ...
end

} else {
  ...
}
```

---

## `[format.port_declaration]`

Controls alignment of
- ANSI port declarations inside module header.
- non-ANSI port declarations inside module body.

Port declarations are split into 5 sections:
1. Direction (`input`, `output`, `inout`)
2. Type + qualifier (`logic`, `wire signed`, etc.)
3. Packed dimension (`[7:0]`)
4. Port name; the names of one declaration (`a, b`) share it
5. Trailing: the unpacked dimensions or the `= default`, up to the `,` or `;`

### `align`

Enable column alignment of the 5 sections across consecutive port declarations. Default: `false`.

```toml
[format.port_declaration]
align = true
```

```systemverilog
// align = true, default widths (align_adaptive = true, every section 12)
input       logic       [7:0]       data                    ,
output      logic                   valid

// align = true, align_adaptive = false,
// section1..4_min_width = 1, section5_min_width = 0
input  logic [7:0] data ,
output logic       valid

// the same, with a default
input  logic [7:0] data      ,
input  logic       enable = 1,
output logic       valid

// align = false
input logic [7:0] data,
output logic valid
```

A port of a module's header that is broken over lines is aligned as far as its first line goes. The section
the line ends in widens no column:

```systemverilog
// align = true, align_adaptive = false,
// section1..4_min_width = 1, section5_min_width = 0
input  logic      [3:0] sel  ,
output pkg::cfg_t [N-
                         1:0] cfg,
output logic            valid
```

---

### `align_adaptive`

When `true` (default), a section wider than its minimum widens only its own line instead of pushing every
port in the group to the same column. Comment lines, blank lines and directives (`` `ifdef ``) between the ports
do not end the group, in a header or in a body. In a body, the later lines of a port broken over lines do.

```toml
[format.port_declaration]
align_adaptive = true
```

---

### `section1_min_width` .. `section5_min_width`

Minimum character width for each alignment section. When `tab_align` is `true`, these are snapped to indent grid.
Section 5 pads the trailing column, so a port's `,` or `;` lines up after it. `0` means no minimum; with
`align_adaptive = false` the `,` and `;` line up then, too. Default: `12` for each section.

```toml
[format.port_declaration]
section1_min_width = 12   # direction column
section2_min_width = 12   # type column
section3_min_width = 12   # dimension column
section4_min_width = 12   # port name column
section5_min_width = 12   # trailing column
```

```systemverilog
// align = true
// align_adaptive = true
// section1_min_width = 10
// section2_min_width = 11
// section3_min_width = 12
// section4_min_width = 13
// section5_min_width = 14
// tab_align = false
input                            i_clk                      ;
input                            i_rst_n                    ;
input     logic      [1:0]       i_data       [7:0]         ;
input     var byte               i_data2                    ;
|        |           |           |            |             |
 section1   section2    section3   section4       section5
```

---

## `[format.var_declaration]`

Controls alignment of variable/signal declarations (`logic`, `wire`, `reg`, etc.) in module body.

Declarations are split into 4 sections:
1. Type + qualifier (`logic`, `wire signed`, etc.)
2. Packed dimension (`[7:0]`)
3. Signal name, with its unpacked dimensions (`mem [16]`)
4. Initializer (`= value`)

### `align`

Enable column alignment across consecutive variable declarations.

Default: `false`.

```toml
[format.var_declaration]
align = true
```

```systemverilog
// align = true, default widths (section1 0, section2 30, section3 30, section4 0)
logic [7:0]                         data                          ;
logic                               valid                         ;

// align = true, section1..3_min_width = 1, section4_min_width = 0
logic [7:0] data ;
logic       valid;

// align = false
logic [7:0] data;
logic valid;
```

An attribute or a comment before a declaration is no part of it: the declaration uses the columns it
can still reach, and widens none of the others. Where every line of a group has one, the columns leave room
for the shortest; minimum widths still count from the indent. The other aligners do the same.

```systemverilog
logic [7:0] count = 0;
(* keep *) logic d = 1;

(* keep *) logic       a ;
(* keep *) logic [3:0] bb;
```

---

### `align_adaptive`

When `true`, each declaration computes its own column widths instead of sharing the widest in the group.

Default: `false`.

```toml
[format.var_declaration]
align_adaptive = true
```

---

### `section1_min_width` .. `section4_min_width`

Minimum character width for each section; `0` means no minimum. With `align_adaptive = false`, a section
is as wide as its widest text in the group of consecutive declarations, or its minimum if that is wider.
Comment lines, blank lines and directives (`` `ifdef ``) between the declarations do not end the group; the later lines of a declaration
broken over lines do.

The names of one declaration (`valid, ready`) share the name section, and so do a name and its unpacked
dimensions (`mem [16]`) or a macro after it (`` a `KEEP ``). When nothing follows the names, the `;` column starts right after the widest of
them, with no extra space. In a group with initializers, the `=` column leaves one space after the widest
names, even when those names have no initializer, and the `;` lines up after the widest initializer. The
blanks before that `;` count toward `column_limit` like any alignment: a line they push past it leaves
the group (see [`column_limit`](#column-limit)).

Defaults: `0`, `30`, `30` and `0`.

```systemverilog
// align = true, section1..4_min_width = 0
logic        [W-1:0] mem2 [D][2]                   ;
logic        [1:0]   x           = 2'b01, y = 2'b10;
int unsigned         cnt         = 0               ;
```

```systemverilog
// align = true, section1_min_width = 0, section2_min_width = 8, section3_min_width = 8
logic    [7:0]   data               = 1;
logic            valid                 ;
int      [15:0]  a_very_long_name_x = 0;
packet_t         p                     ;

// align = true, section1..4_min_width = 0
logic    [7:0] data        ;
logic          valid, ready;
logic    [7:0] mem [16]    ;
packet_t       p           ;
```

```toml
[format.var_declaration]
section1_min_width = 16    # type column
section2_min_width = 12   # dimension column
section3_min_width = 20   # signal name column
section4_min_width = 16    # initializer column (minimum width; 0 = no minimum)
```

```systemverilog
logic           [7:0]       dout                = 8'hFF         ;
logic           [8:0]       din                 = 8'hFF         ;
packet_t        [1:0]       test_init           = 8'hFF         ;
packet_t                    test_init2          = 8'hFF         ;
|               |           |                   |               |
    section1      section2          section3        section4
```

---

## `[format.instance]`

Controls formatting of module instantiation port connections.

### `align`

Align port connections across lines in an instance. With `align = true`, one space also separates the instance name from `(`; with `align = false`, the `(` follows the name directly.

Default: `false`.

```toml
[format.instance]
align = true
```

```systemverilog
// align = true
m_fifo u_fifo (
  .clk   (clk  ),
  .data  (data ),
  .valid (valid)
);

// align = false
m_fifo u_fifo(
  .clk(clk),
  .data(data),
  .valid(valid)
);
```

Two or more named parameter overrides are aligned the same way, one per line. A single override and positional ones
(`#(8, 16)`) stay on one line while they fit.

```systemverilog
// align = true
m_fifo #(
  .WIDTH             (8 ),
  .DEPTH             (16),
  .ALMOST_FULL_LEVEL (14)
) u_fifo (
  .clk (clk)
);

// align = false
m_fifo #(.WIDTH(8), .DEPTH(16), .ALMOST_FULL_LEVEL(14)) u_fifo(
  .clk(clk)
);
```

---

### `port_indent_level`

Number of indent levels for port lines, and for the lines of a block of parameter overrides, relative to the
instantiation line.

Default: `1`.

```toml
[format.instance]
port_indent_level = 1
```

```systemverilog
// port_indent_level = 1, indent_size = 4
m_fifo u_fifo(
    .clk(clk)
);

// port_indent_level = 2, indent_size = 4
m_fifo u_fifo(
        .clk(clk)
);
```

---

### `instance_port_name_width`

Total field width from `.` to `(` — controls spacing between the port name and the opening parenthesis.

Default: `1`.

```toml
[format.instance]
instance_port_name_width = 10
```

```systemverilog
// instance_port_name_width = 10
m_fifo u_fifo (
    .clk       (clk  ),
    .data      (data ),
);
```

---

### `instance_port_between_paren_width`

Total field width from `(` to `)` — controls spacing between the signal name and the closing parenthesis.

Default: `0`.

```toml
[format.instance]
instance_port_between_paren_width = 10
```

```systemverilog
// instance_port_between_paren_width = 10
m_fifo u_fifo (
    .clk  (clk       ),
    .data (data      ),
);
```

---

### `align_adaptive`

When `true`, the columns stand at the minimum widths, and a longer name or value moves only the columns it runs into. When `false`, all ports in the instance share common alignment columns.

Default: `false`.

```toml
[format.instance]
align_adaptive = false
```

```systemverilog
// align = true, align_adaptive = false
m_fifo u_fifo (
  .clk            (clk           ),
  .data           (data          ),
  .very_long_text (              ),
  .din            (very_long_text)
);

// align = true, align_adaptive = true,
// instance_port_name_width = 6, instance_port_between_paren_width = 10
m_fifo u_fifo (
  .clk  (clk       ),
  .data (data      ),
  .very_long_text (),
  .din  (very_long_text)
);
```

---

### `space_inside_paren`

Insert spaces inside the parentheses of a named port connection and of a named parameter override. An empty
connection stays `()`. Calls inside a connection follow `[format.function_call].space_inside_paren`.

Default: `false`.

```toml
[format.instance]
space_inside_paren = false
```

```systemverilog
// false
m_fifo #(.WIDTH(8)) u_fifo(
  .clk(clk),
  .data(pick(a, b))
);

// true
m_fifo #(.WIDTH( 8 )) u_fifo(
  .clk( clk ),
  .data( pick(a, b) )
);
```

---

### `parameter_layout`

Where the lines of a parameter override list go when it takes more than one: `"block"` puts them one level in, with the
`)` on its own line; `"hanging"` lines them up under the first one, and gives way to `"block"` when a comment or a
directive (`` `ifdef ``) stands right after the `#(`, or a directive right before the `)`. Independent of
`[format.module].parameter_layout`, which is for parameter declarations.

Default: `"block"`.

```toml
[format.instance]
parameter_layout = "block"
```

```systemverilog
// parameter_layout = "block", align = true
m_fifo #(
  .WIDTH (8 ),
  .DEPTH (16)
) u_fifo (
  .clk (clk)
);

// parameter_layout = "hanging", align = true
m_fifo #(.WIDTH (8 ),
         .DEPTH (16)) u_fifo (
  .clk (clk)
);
```

---

### `instance_parameter_name_width`

`instance_port_name_width` for parameter overrides: the field from `.` to `(`.

Default: `1`.

```toml
[format.instance]
instance_parameter_name_width = 10
```

```systemverilog
// instance_parameter_name_width = 10
m_fifo #(
  .WIDTH    (8 ),
  .DEPTH    (16)
) u_fifo (
  .clk (clk)
);
```

---

### `instance_parameter_between_paren_width`

`instance_port_between_paren_width` for parameter overrides: the field from `(` to `)`.

Default: `0`.

```toml
[format.instance]
instance_parameter_between_paren_width = 4
```

```systemverilog
// instance_parameter_between_paren_width = 4
m_fifo #(
  .WIDTH (8   ),
  .DEPTH (16  )
) u_fifo (
  .clk (clk)
);
```

---

## `[format.function_call]`

Controls formatting of function/task calls.

### `break_policy`

Whether a call's arguments may break onto separate lines.

- `"never"` — the call stays on one line; only what cannot share a line still ends one there: a `//` comment, a `/* */` you ended a line with after a comma, a comment on its own line, a preprocessor directive, and (with `column_limit = 0`) a `{...}` / `'{...}` argument you broke
- `"auto"` — the call breaks where [`column_limit`](#column-limit) calls for it; with no limit, a call
  you broke [stays broken](#without-a-limit)

Neither counts a call's arguments: as in clang-format, the width decides where a call breaks. With
`"never"` the call stays on one line, but the statement around it can still break at an operator.

The value `"always"` and the `arg_count` option, which broke a call by its number of arguments whatever
its width, were removed. A config that still sets either gets a warning, and the call is laid out as
under `"auto"`.

Default: `"auto"`.

```toml
[format.function_call]
break_policy = "auto"
```

```systemverilog
// break_policy = "never", column_limit = 30
    foo(alpha_argument, beta_argument, gamma);
    x = alpha_argument +
        beta_argument + gamma;
```

---

### `layout`

How to indent broken arguments. It sets the shape a broken call takes; whether a call breaks is
decided by `break_policy` and [`column_limit`](#column-limit).

- `"block"` — one argument per line, one level in from the call, the `)` on its own line
- `"hanging"` — arguments aligned after the opening parenthesis. When that costs more (the call starts
  far to the right), the arguments start on the next line at a continuation indent instead, and the `)`
  stays after the last one. So they do when an argument before the last holds a block of several lines
  (`foo(r.randomize() with {...}, b)`)

Default: `"block"`.

```toml
[format.function_call]
layout = "block"
```

```systemverilog
// layout = "block"
foo(
  a,
  b,
  c
);

// layout = "hanging"
foo(a,
    b,
    c);

// layout = "hanging", column_limit = 40
  assign value_of_interest =
             compute_value(
                 alpha_argument,
                 beta_argument);
```

---

### `space_before_paren`

Insert a space between the function name and the opening `(`.

Default: `false`.

```toml
[format.function_call]
space_before_paren = false
```

```systemverilog
// false
foo(a, b);
// true
foo (a, b);
```

---

### `space_inside_paren`

Insert spaces inside function call parentheses. An empty argument list stays `()`. Instance connections
(`.clk(clk)`, `#(.WIDTH(8))`) are not calls; they follow `[format.instance].space_inside_paren`.

Default: `false`.

```toml
[format.function_call]
space_inside_paren = false
```

```systemverilog
// false
foo(a, b);
// true
foo( a, b );
```

---

## `[format.function_declaration]`

Controls formatting of `function` and `task` declaration port lists.

Declaration spacing is intentionally limited to the gap before the opening parenthesis. Unlike `[format.function_call]`, declarations do not currently expose `space_inside_paren`; declaration port-list interior spacing is normalized by the formatter's declaration layout rules.

### `layout`

How to indent broken port arguments.

- `"block"` — ports indented one level from the declaration
- `"hanging"` — ports aligned to the opening parenthesis

A declaration breaks when it passes [`column_limit`](#column-limit), when a
comment or a preprocessor directive (`` `ifdef ``) ends a line among its ports,
or when a port holds a `struct`/`union` body (`input struct packed {...} p`):
the body's members go one level in from that port. With `"hanging"`, a body
before the last port breaks after the `(` first, and every port starts a line
at a continuation indent. `"hanging"` gives way to
`"block"` when a comment or a directive stands right after the `(`, or a
directive right before the `)`: there is no first port to hang from, or no
last one to close on.

Default: `"block"`.

```toml
[format.function_declaration]
layout = "block"
```

```systemverilog
// layout = "block"
function void foo(
  input logic a,
  input logic b
);

// layout = "hanging"
function void foo(input logic a,
                  input logic b);
```

---

### `space_before_paren`

Insert a space between the declared function/task name and the opening `(`.

Default: `false`.

```toml
[format.function_declaration]
space_before_paren = false
```

```systemverilog
// space_before_paren = false
function int add_number(
  input int a,
  input int b,
  output int result
);

// space_before_paren = true
function int add_number (
  input int a,
  input int b,
  output int result
);
```

---

## `[format.module]`

Controls module header formatting.

### `parameter_layout`

- `"block"` — parameters indented one level
- `"hanging"` — parameters aligned to `#(`; a block when a comment or a
  preprocessor directive (`` `ifdef ``) stands right after the `#(`, or a
  directive right before the `)`. A `struct`/`union` body before the last parameter
  breaks after the `#(` first, as in a function declaration

Default: `"block"`.

```toml
[format.module]
parameter_layout = "block"
```

```systemverilog
// parameter_layout = "block"
module m_top #(
  parameter WIDTH = 8,
  parameter DEPTH = 16
)(
  ...
);

// parameter_layout = "hanging"
module m_top #(parameter WIDTH = 8,
               parameter DEPTH = 16)(
  ...
);
```

---

### `non_ansi_port_per_line_enabled` / `non_ansi_port_per_line`

When enabled, non-ANSI port lists are wrapped with a fixed number of ports per line.

Defaults: `false` and `1`.

```toml
[format.module]
non_ansi_port_per_line_enabled = true
non_ansi_port_per_line = 3
```

```systemverilog
// non_ansi_port_per_line = 3
module m_top(
  a, b, c,
  d, e, f,
  g
);
```

---

### `non_ansi_port_max_line_length_enabled` / `non_ansi_port_max_line_length`

When enabled, non-ANSI port lists are wrapped based on maximum line length.
If both `non_ansi_port_per_line_enabled` and `non_ansi_port_max_line_length_enabled` are enabled,
both constraints are applied: a line break is inserted when either the fixed port count is reached
or adding the next port would exceed the maximum line length.

Defaults: `false` and `80`.

```toml
[format.module]
non_ansi_port_max_line_length_enabled = true
non_ansi_port_max_line_length = 80
```

---

## `[format.enum_declaration]`

Controls alignment of enum member declarations.

### `align`

Align enum names and values across members.

Default: `false`.

```toml
[format.enum_declaration]
align = true
```

```systemverilog
// align = true
typedef enum logic [1:0] {
  IDLE    = 2'b00,
  ACTIVE  = 2'b01,
  DONE    = 2'b10
} state_t;

// align = false
typedef enum logic [1:0] {
  IDLE = 2'b00,
  ACTIVE = 2'b01,
  DONE = 2'b10
} state_t;
```

---

### `align_adaptive`

Per-member adaptive alignment instead of block-wide alignment.

Default: `false`.

```toml
[format.enum_declaration]
align_adaptive = false
```

```systemverilog
// align = true
// align_adaptive = true
typedef enum logic [1:0] {
    IDLE            = 2'b00,
    ACTIVE          = 2'b01,
    DONE            = 2'b10,
    VERY_LONG_TEXT  = 2'b11
} state_t;

// align = true
// align_adaptive = false
typedef enum logic [1:0] {
    IDLE           = 2'b00,
    ACTIVE         = 2'b01,
    DONE           = 2'b10,
    VERY_LONG_TEXT = 2'b11
} state_t;
```

---

### `enum_name_min_width`

Minimum character width for an enum member's name. The blank before `=` comes on top of it: on every member
once one of the group has a value or `enum_value_min_width` is set, and with `align_adaptive` and no
`enum_value_min_width` only on the members with a value.

Default: `1`.

```toml
[format.enum_declaration]
enum_name_min_width = 1
```

---

### `enum_value_min_width`

Minimum character width for the enum value column. Set to `0` to disable value-column alignment.

Default: `0`.

```toml
[format.enum_declaration]
enum_value_min_width = 0
```

---

## `[format.modport]`

Controls alignment of modport declarations inside interfaces.

### `align`

Align direction and signal columns across modport members. The names of one direction on one line
(`input a, b,`) are one field: only the `,` after the last of them lines up.

Default: `false`.

```toml
[format.modport]
align = true
```

```systemverilog
// align = true (align_adaptive = false: the `,` lines up after the widest signal)
modport master (
  input  clk  ,
  input  rst_n,
  output valid
);

// align = true, align_adaptive = true
modport master (
  input  clk,
  input  rst_n,
  output valid
);

// align = false
modport master (
  input clk,
  input rst_n,
  output valid
);
```

---

### `align_adaptive`

When `true`, each modport member computes its own column widths instead of sharing the widest in the group.

Default: `false`.

```toml
[format.modport]
align_adaptive = true
```

---

### `direction_min_width`

Minimum character width for the direction column (`input`, `output`).

Default: `1`.

```toml
[format.modport]
direction_min_width = 1
```

---

### `signal_min_width`

Minimum character width for the signal name column.

Default: `0`.

```toml
[format.modport]
signal_min_width = 0
```

---

## `[format.macros]`

Controls how user-defined macros are classified for formatting purposes. Macro classification affects wrapping, indentation, and spacing decisions. See [`macros.md`](macros.md) for the full option reference, available role lists, and examples.

The lists you set **extend** the built-in UVM defaults; they do not replace them. A built-in macro cannot be removed or moved to another role. See [Built-in defaults](macros.md#built-in-defaults) for the list.

No macro is `whitespace_sensitive` by default. To keep a macro's arguments exactly as written, list it, for example OpenTitan's `DV_CHECK_FATAL`:

```toml
[format.macros]
whitespace_sensitive = ["DV_CHECK_FATAL"]
```

---
