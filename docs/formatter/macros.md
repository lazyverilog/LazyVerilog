# Formatter macro policy

The formatter cannot expand macros, so it treats them conservatively. Tell it what your macros are
in `lazyverilog.toml`:

```toml
[format.macros]
object_like_expr = ["MY_WIDTH"]
function_like_expr = ["MY_CLAMP"]
statement_like = ["DV_CHECK_EQ"]
declaration_like = ["MY_REG_FIELD"]
control_flow_like = ["MY_IF"]
statement_terminator_like = ["SEMI"]
block_begin_like = ["MY_BLOCK_BEGIN"]
block_end_like = ["MY_BLOCK_END"]
whitespace_sensitive = ["DV_CHECK_FATAL"]
```

Names work with or without the leading backtick. Put a macro in one role only.
`whitespace_sensitive` is an extra safety flag that can go with any role.
The text between the macro's parentheses is kept byte for byte: gaps, line breaks and
comments. The invocation itself is still placed and indented by its role.

No macro is whitespace-sensitive by default. OpenTitan's `DV_CHECK_FATAL`, for example, takes
an expression it stringifies into its error message, so an OpenTitan project lists it as above.

## Built-in defaults

The formatter already knows the UVM macros below. Your lists **extend** these defaults; they do
not replace them. A built-in macro cannot be removed or moved to another role: listing it under a
different role is reported as an error ("`uvm_object_utils` is a built-in declaration_like
macro; built-in roles cannot be changed"). Listing it again under its own role is harmless.

| Role | Built-in macros |
|------|-----------------|
| `statement_like` | `uvm_info`, `uvm_warning`, `uvm_error`, `uvm_fatal`, `uvm_create`, `uvm_create_on`, `uvm_send`, `uvm_send_pri`, `uvm_rand_send`, `uvm_rand_send_with`, `uvm_rand_send_pri`, `uvm_rand_send_pri_with`, `uvm_do`, `uvm_do_with`, `uvm_do_on`, `uvm_do_on_with`, `uvm_do_pri`, `uvm_do_pri_with`, `uvm_do_on_pri`, `uvm_do_on_pri_with`, `uvm_field_int`, `uvm_field_enum`, `uvm_field_object`, `uvm_field_array_int`, `uvm_field_array_object`, `uvm_field_queue_int`, `uvm_field_queue_object`, `uvm_field_string` |
| `declaration_like` | `uvm_object_utils`, `uvm_component_utils`, `uvm_object_param_utils`, `uvm_component_param_utils`, `uvm_sequence_utils` |
| `block_begin_like` | `uvm_object_utils_begin`, `uvm_component_utils_begin`, `uvm_object_param_utils_begin`, `uvm_component_param_utils_begin`, `uvm_sequence_utils_begin` |
| `block_end_like` | `uvm_object_utils_end`, `uvm_component_utils_end`, `uvm_object_param_utils_end`, `uvm_component_param_utils_end`, `uvm_sequence_utils_end` |

`object_like_expr`, `function_like_expr`, `control_flow_like`, `statement_terminator_like` and
`whitespace_sensitive` have no built-in entries.

## Macros without a role

The formatter does not know what a macro with no role expands to, so it goes by how you wrote it.

If you ended the line after the macro (only a comment may follow), the line break stays, wherever the
macro is: in a statement block, a port or instance list, a call, an expression, a constraint. The next
line is placed by what it is:

- Inside an expression that has not ended (after `=`, an operator or an opening delimiter), it
  continues the expression, one level in. A line that no expression goes on with ends the statement
  instead: a statement's keyword, a label, or an assignment or a timing control of its own
  (`` q <= #1 `V `` then `r <= #1 a;`). In a
  procedural block, `r <= a;` after an assignment is one too: a comparison you break just there
  (`` q <= a `AND `` then `b <= c;`) splits, unless it stands in parentheses. Elsewhere `<=` compares and
  the line continues.
- Where the macro starts an item, a line that starts with an operator (`+ b`, `= 2`, `|-> b`, `#(`)
  continues it, one level in. Any other line starts a new item in the macro's column: the next
  statement, port or constraint.
- Elsewhere in an item, a line that can only start an item does (`` typedef logic `T `` then `wire w;`,
  `` foo #(3) `I(a) `` then `bar #(3) u(a);`): the macro holds the `;`. Any other line continues the item,
  one level in (`` sub `PARAMS `` then `u(.a(a));`), and so does one that the word before the macro waits
  for (`` function `LIFETIME `` then `void f();`).
- In a property or sequence every line continues it: it is one expression.

Some places are the formatter's whatever the macro is, so a line break there does not stay: a `,`,
`;`, `)`, `]` or `}` joins the macro's line (`` repeat (`N) ``), and after a timing control
(`` @`EV ``, `` #`D ``) the statement it controls is placed as after `@ev`.

```systemverilog
class c;
  `uvm_component_new
  int a = 0;       // stays on its own line
  `T_DATA d0;      // stays joined
endclass

module m(
  input a,
  `CONN            // a new port
  .b(b)
);
  assign y = `A
    + b;           // continues the expression
endmodule
```

If more code follows on the macro's line, the next token decides. `` `T_DATA d0; `` stays a
declaration, and `` `CHECK(x) assign a = b; `` is two items.

A role always wins: an `object_like_expr` or `function_like_expr` macro joins what follows even if
you broke the line after it, and a `statement_like` or `declaration_like` macro ends its line even
if you did not. Only before `,`, `;`, a closing `)`, `]` or `}`, or the `?` or `:` of a conditional does
no macro end its line: it is an argument or an operand there, as in
`` `CHECK(`uvm_error("a", "b"), c) ``, or its own `;` follows.

## Roles

| Role | Use for | Effect |
|------|---------|--------|
| `object_like_expr` | A macro with no arguments that stands for a value: `` `MY_WIDTH `` | Formatted like an ordinary operand |
| `function_like_expr` | A macro call that yields a value: `` `MIN(a, b) `` | An expression item that can sit in argument lists |
| `statement_like` | A complete statement: `` `uvm_info(...) `` | Line break after it, except before `,` `;` `)` `]` `}` or a conditional's `?` `:` |
| `declaration_like` | Declaration-level macros: `` `uvm_object_utils(T) `` | Line break after it, except before `,` `;` `)` `]` `}` or a conditional's `?` `:` |
| `control_flow_like` | A macro used like `if`: `` `MY_IF(en) `` | No alignment inside; no forced break. Use `statement_like` if it should end the line |
| `statement_terminator_like` | A macro that expands to a statement's `;`: `` `define SEMI ; `` | Ends the statement it closes: line break after it, and the next statement is formatted as a new one |
| `block_begin_like` | Opens a block: `` `uvm_object_utils_begin `` | Line break, then indents what follows |
| `block_end_like` | Closes that block | Un-indents, then line break |
| `whitespace_sensitive` | Arguments whose exact spacing matters | Arguments are left exactly as written |

```systemverilog
class my_item extends uvm_object;
  `uvm_object_utils_begin(my_item)
    `uvm_field_int(addr, UVM_DEFAULT)
    `uvm_field_int(data, UVM_DEFAULT)
  `uvm_object_utils_end
endclass
```

## Always true

- `` `ifdef ``, `` `else ``, `` `endif ``, and single-line `` `define `` stay on their own lines: a conditional
  inside a dimension breaks the dimension too. The one exception is an attribute instance
  (`` (* keep = x[`ifdef A 1 `else 2 `endif] *) ``), which is always kept on one line.
- Conditional directives (`` `ifdef ``, `` `ifndef ``, `` `elsif ``, `` `else ``, `` `endif ``) start at column 0;
  `` `include `` and `` `define `` take the block's indent.

```systemverilog
// input
module m;
  logic [`ifdef WIDE 63 `else 31 `endif :0] data;
endmodule

// output
module m;
  logic [
`ifdef WIDE
    63
`else
    31
`endif
  :0] data;
endmodule
```
- Multiline `` `define `` bodies are left verbatim.
- Text between `// verilog_format: off` and `// verilog_format: on` is left verbatim.

## How branches are formatted

Each branch of an `` `ifdef `` is laid out with the code around it as it is when that branch is compiled.
The formatter lays the file out once per branch selection and gives each line the layout from the first
selection it is in, as clang-format does. So code outside a chain takes the layout it has with the first
branch of every chain, and a later branch is indented as if it replaced the first.

```systemverilog
// input
module m;
always_ff @(posedge clk or
`ifdef ASYNC_HIGH
posedge rst)
`else
negedge rst_n)
`endif
begin
q <= d;
end
endmodule

// output
module m;
  always_ff @(posedge clk or
`ifdef ASYNC_HIGH
    posedge rst)
`else
    negedge rst_n)
`endif
  begin
    q <= d;
  end
endmodule
```

- Chains side by side share their selections: a file of many `` `ifdef ``/`` `else `` chains is laid out twice.
  Nested chains add selections: every selection is laid out, however many there are, so a branch is always
  formatted with the code it compiles with. Formatting time grows with the number of selections, so a file
  with deep nesting and several multi-way chains at each level takes longer to format. Unbalanced files are laid out per selection too: an open chain
  closes at end of file, a stray `` `else ``/`` `elsif ``/`` `endif `` is a plain directive line, and a second `` `else ``
  starts one more branch. Code after a chain whose branches differ in block depth (one branch opens a `begin` the
  others do not) follows the first branch, as clang-format does.
- A `verilog_format: off` region inside a branch stays as written, and the rest of the file, that branch
  included, is laid out per selection. A region that hides a directive (an `` `else `` of a chain opened before
  the region, say) acts as the conditional directives it hides, in order, where it stands.
- Alignment works on the finished lines as before: instance and ANSI port columns still run across a chain,
  and a directive line still ends a declaration's alignment group.
- A function call with a conditional directive among its arguments breaks at every argument, as a function's
  formals and an instance's ports do, so every branch gets the same layout.
- A line that continues a statement moves with the line it continues, even where another chain changed that
  line's indent.

## Choosing a role

- Substitutes a value: `object_like_expr` or `function_like_expr`.
- A complete action: `statement_like`.
- Appears where a declaration would: `declaration_like`.
- Changes indentation: `block_begin_like` and `block_end_like`.
- Formatting its arguments could change the meaning: `whitespace_sensitive`, or wrap the region in
  `// verilog_format: off` / `on`.

## Registering a role from the editor

The formatter never reads definitions from other files or from the index: its output depends on the
file and `lazyverilog.toml` only, so `lazyverilog-fmt` and CI format the same way as the editor. (It
does read the file's own multi-line `` `define ``s, whose usages in that file it keeps as written.) The
language server reads every definition, and on a macro with no role it offers a code action that
writes the config line for you:

```systemverilog
`define FOO 1;

module m;
  initial begin
    x = `FOO      // cursor here: "Register FOO as statement_terminator_like in lazyverilog.toml"
    y = 2;
  end
endmodule
```

Accepting it adds `"FOO"` to `statement_terminator_like` under `[format.macros]` of the
`lazyverilog.toml` that governs the file (the section is created if missing; the rest of the file is
kept as written). The role comes from the body:

| Body | Role |
|------|------|
| A statement or block: starts with `begin`, `if`, `for`, `foreach`, `while`, `repeat`, `case`, `fork`, ... and ends with `;` or its closing keyword | `statement_like` |
| Anything else that ends with `;`, a declaration such as `logic a;` included | `statement_terminator_like` |
| A complete expression with no `;` | `object_like_expr`, or `function_like_expr` for a macro with arguments |
| Exactly another macro's usage, nothing after it (`` `define MY_INFO(m) `uvm_info("T", m, UVM_LOW) ``) | That macro's role (`statement_like` here); none if it has none. With more after the usage (`` `ASSERT_EXPR(x); ``) the rows above apply |

For a macro that declares something, `declaration_like` is usually the better choice; write it
yourself.

The action is not offered when the macro already has a role or is `whitespace_sensitive`, when no
definition is found, when its definitions map to different roles, when the body maps to none of the
rows above (a declaration head without `;`, such as `logic [7:0]`, for one), or when no
`lazyverilog.toml` governs the file (it never creates one).

Save `lazyverilog.toml` after accepting: the new role takes effect when the file is saved, and the
next action is computed from the saved file. The Neovim plugin and the VS Code extension save it for
you when it had no unsaved changes before the edit; otherwise they leave your changes alone and ask
you to save. In other editors, save it yourself before accepting another one.
