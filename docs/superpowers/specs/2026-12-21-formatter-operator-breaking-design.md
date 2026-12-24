# Formatter: one cost-based line breaker, as clang-format

Status: draft for the owner's approval.

## Intent

The formatter breaks a line only inside brackets, and decides whether a list
breaks with a set of fixed rules. An expression longer than `column_limit` with
no list in it stays too long; one with a list breaks inside the list even when an
operator is the natural place; and some lists never break for length at all:

```systemverilog
// column_limit = 50, main today
  assign valid = req_valid && !stall && grant[idx] && ready_q;   // 62 columns
  assign y = foo(a, b) + bar(cccc, dddd) + baz(
                                             eeee
                                           );
  assign bus = {aaaa_sig, bbbb_sig, cccc_sig, dd};               // never breaks
```

When the user breaks such a line by hand, the formatter joins it again.

The owner's decisions: every line-break decision on a statement is made by one
cost function, the way clang-format makes it, and every layout decision follows
clang-format. clang-format formats Verilog itself (`--assume-filename=x.sv`), so
its output is the reference.

## Reference output

clang-format 23.1.6, `{BasedOnStyle: LLVM, ColumnLimit: 50}`, `.sv` input:

```systemverilog
  assign valid = req_valid && !stall &&
                 grant[idx] && ready_q;
  assign y = foo(a, b) + bar(cccc, dddd) +
             baz(eeee);
  assign sel = mode ? long_value_one
                    : long_value_two;
  assign q = cond_a   ? value_true_long
             : cond_b ? other_v
                      : dflt;
  always_comb begin
    if (req_valid && !stall && grant[idx] &&
        ready_q && en)
      x = 1;
    nxt = (state == IDLE) ? (start ? RUN : IDLE)
                          : (done ? IDLE : state);
  end
```

With one list item per line (`BinPackArguments: false`,
`AlignAfterOpenBracket: Align`, ColumnLimit 40), the reference for
`layout = "hanging"`:

```systemverilog
  assign bus = {aaaa_sig,
                bbbb_sig,
                cccc_sig,
                dd};
  assign y = f(g(aaaa, bbbb, cccc),
               dddd);
  assign w = foo(a, b) +
             compute(first_arg,
                     second,
                     third);
```

## Decisions

### What is decided by cost

With `column_limit > 0`, the layout of a statement line is the cheapest of all
candidate layouts (clang-format's `UnwrappedLineFormatter::analyzeSolutionSpace`).
Candidate breaks:

- after a binary operator (`BreakBeforeBinaryOperators: None`);
- before a ternary `?` and its `:` (`BreakBeforeTernaryOperators: true`);
- after an assignment's `=` / `<=`;
- inside any bracketed list: calls, nested calls, calls inside selects or
  dimensions, concatenations `{}`, patterns `'{}`, parameter and port lists of
  calls and declarations, macro-call rows.

Costs and width are clang-format's LLVM ones: `PenaltyExcessCharacter` 1000000
per column past the limit, `PenaltyBreakAssignment` = assignment precedence,
`PenaltyBreakBeforeFirstCallParameter` 19, a break at a binary operator costs its
precedence level (`||` 4, `&&` 5, … `+` 13, `*` 14), a conditional
`prec::Conditional`, a `,` 1, otherwise 3; plus the rest of
`TokenAnnotator::splitPenalty` and `ContinuationIndenter` that applies to tokens
Verilog has. The search stops at clang-format's state limit (10000) and takes the
cheapest layout found.

Width is counted as clang-format counts it: the whole line, including the `;` or
`,` after a list's `)` and a trailing `//` or `/* */` comment (owner decision).

### What stays fixed: the user's style options

These are style choices, not length rules. They restrict the candidates; the cost
picks among what is left:

- `function_call.break_policy`: `"never"` removes the break candidates inside
  calls; `"always"` forces a call with arguments to break; `"auto"` lets cost
  decide.
- `function_call.arg_count` (owner: keep): a call with that many arguments or more
  must break.
- `layout` / `parameter_layout` (`block`, `hanging`): a list that breaks is laid
  out one item per line in its layout. Nothing is bin-packed: clang-format's
  default packs arguments; lazyverilog keeps its layouts. `hanging` matches
  clang-format's `BinPackArguments: false` + `AlignAfterOpenBracket: Align`;
  `block` has no clang-format equivalent that formats Verilog well, so its line
  columns keep today's rule (`list_indent_rule()`), and only whether it breaks is
  decided by cost.
- Structural breaks stay as they are: comments, directives, statement ends,
  macro role rules, `keeps_line_break`, instance and module port lists that are
  laid out one per line by their own options. The search honors them as fixed
  breaks.

### What goes away

The length rules that stood in for a cost function: "a call is not broken when
that would not help", "a nested call / a call in a select or dimension never
breaks", "concatenations and patterns never break for length", "macro calls side
by side break between the calls" (#275), `tail_width()`'s keep-the-ternary-on-the-
call-line rule, and any other rule in WrapPass that answers "the line is too long,
where do I break". Each is deleted when the search covers its case; its tests are
kept and their expectations replaced by the search's (listed in the PR).

### Continuation columns (clang-format)

- After an operator break: the column of the expression's first operand
  (`AlignOperands: Align`).
- Inside brackets: after the open bracket (`AlignAfterOpenBracket: true`); the
  `if (` condition too.
- Nested ternaries line their `?` up (`cond_a   ?` / `: cond_b ?`).
- After an `=` break: the statement's start + `ContinuationIndentWidth` (4
  columns, clang-format's value; e.g. `assign vv =` / 13 spaces).
- `block` lists: today's columns.

These columns are `WrapMetadata::line_indent` with `indent_anchor` = the token
they line up with; IndentPass takes them, AlignPass shifts them by the padding
before the anchor (`AlignMetadata::indent_shift`), as broken lists work today.
The nested-ternary padding is a `spaces_before` decided by WrapPass and kept by
SpacingPass (builder: name the one owner; each pass writes only its own
metadata).

### `column_limit = 0` (owner decision A)

No limit: nothing breaks for length. A line break the user wrote stays wherever
clang-format would keep it (`ColumnLimit: 0` "respects the input's line breaking
decisions within statements unless they contradict other rules"):

| user broke the line | clang-format, ColumnLimit 0 | here |
|---|---|---|
| after a binary operator | kept | kept |
| before a binary operator | joined (contradicts break-after) | joined |
| before `?` / `:` | kept | kept |
| after `=` | kept | kept |
| inside a list | kept (bin-packed) | the list breaks in its layout (one item per line) |

Kept lines take the continuation columns above. The input break comes from a
lexer fact: `LexemeFacts::ends_source_line` (already computed for macros) on the
token before the break. CLAUDE.md's formatter rule lists `ends_source_line` as an
allowed exception; extend it to "and a line break the user wrote where
clang-format keeps one, with no column limit". With a limit the fact is ignored
(clang-format reflows).

### Unchanged

- Alignment never breaks a line; WrapPass measures unaligned; AlignPass gives way
  (`align-past-limit`).
- Tokens never change; formatting is idempotent.
- Spacing options (clang-format prints `[7 : 0]`; lazyverilog keeps its own).
- Branch runs: the search runs inside each `` `ifdef `` run; merging is unchanged.

## Approaches considered

| | Approach | Result vs clang-format |
|---|---|---|
| Chosen: cost for every break, options as constraints | One search decides operators and lists | Same except bin-packing and `block` columns |
| (가) cost for operators and `auto` call breaks; other list rules fixed | Smaller | Keeps the length rules beside the search: rejected as a stopgap |
| C: lowest precedence first, greedy | Rules instead of cost | Differs on nested ternaries and operator-vs-bracket choices: rejected |
| B: lists first, operators if still too long | Smallest | Differs on `foo(..) + bar(..) + baz(..)`: rejected |

## Testing

- **Reference tests**: expected output generated once with clang-format (LLVM,
  ColumnLimit N, `.sv`; `BinPackArguments: false` + `AlignAfterOpenBracket:
  Align` where lists break, for `hanging`), checked in; CI does not run
  clang-format. Cover operator chains, mixed precedence, nested ternary, `if`
  conditions, `<=`, `=` breaks, nested calls, `{}` / `'{}`, trailing comments and
  `;` at the limit ±1.
- **Limit 0**: each row of the table above.
- **Options**: `never`, `always`, `arg_count`, `block`, `hanging` with operators
  in and around the list.
- Existing suite: every changed expectation listed in the PR with old/new.
- Idempotency of every new test; corpus drift (ibex, cva6, cv32e40p × default,
  all_align, tight) read by hand; mutation sweep.
- `[scaling]` guard: a long expression vs a structurally identical shorter one,
  as a ratio (min of N runs).

## Delivery

One branch, merged once, in three steps the plan orders: (1) the search with
operator, ternary and `=` breaks; (2) lists as search decisions under the option
constraints; (3) delete the replaced length rules and update
`docs/formatter/options.md` (`column_limit`, `[format.function_call]`). Steps are
not merged alone: step 1 alone is the stopgap (가).

## Left to the builder

The search's state and data structures, the cost of breaking a list in each
layout (starting point: `PenaltyBreakBeforeFirstCallParameter` for the first
break and `,` per item), the token set per precedence level, which pass owns the
ternary padding, and where the search sits in `WrapPass::run()`.
