# AutoFunc under `function_call.layout = "hanging"` — design (short)

Owner-approved 2026-12-24 (backlog item ⑧, "전부다 진행해").

## Intent

Since the cost line breaker (#295), a user break written after a call's `(`
is kept with `column_limit = 0`. AutoFunc generates its call text with a line
break right after `(`, so under `function_call.layout = "hanging"` the
formatter keeps that break and the result is

```
foo(
    a,
    b);
```

(`name(` alone, arguments at +4) instead of the hanging layout the user
asked for (`foo(a,` / `    b);` aligned after the `(`).

## Goal

AutoFunc's output follows the user's `[format.function_call]` layout: under
`"hanging"` the first argument goes on the `(` line and the rest align after
it; under `"block"` (the default) the output is unchanged. The generated text
must be a fixed point of the formatter under the same config (formatting it
again changes nothing).

General rule, not a special case: the generator writes the break the layout
itself would write (block: after `(`; hanging: none after `(`), or it hands
the text to the formatter and takes its result. The builder picks whichever
fits how AutoFunc already produces text; say which and why.

## Non-goals

No change to AutoFunc's content (which arguments, order, comments), to block
layout output, or to the formatter.

## Verification

A test per layout (block unchanged, hanging new) that also checks the
formatter leaves the generated text unchanged; existing AutoFunc tests green;
full ctest green.
