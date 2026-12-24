# AutoFunc

**Code action.** Fills in the missing arguments of a function or task call from its signature. Put the
cursor on the function or task name of a call. A call that already has every argument is offered the
action too: it rewrites the call with one argument per line (named, with `use_named_arguments`).

```systemverilog
task add_number(input int a, input int b, output int result);
    result = a + b;
endtask

module top;
    int x, y, sum;

    initial begin
        add_number(x, y);
    end
endmodule
```

With the cursor on `add_number`, the call becomes (`[format] indent_size = 4`):

```systemverilog
        add_number(
            .a(x),
            .b(y),
            .result(result)
        );
```

With `[format.function_call] layout = "hanging"` the first argument stays on the `(` line and the
rest align after it:

```systemverilog
        add_number(.a(x),
                   .b(y),
                   .result(result));
```

Arguments you already wrote are kept, and each missing one is filled with the parameter's own name.
An empty call such as `add_number(` gets the arguments `.a(a)`, `.b(b)`, `.result(result)`. With
`use_named_arguments = false` the call above gets `x`, `y`, `result`.

The result is laid out by the [formatter](../formatter/options.md#format-function-call) and breaks where
your function-call `layout` does, so formatting the file again leaves it as it is. The whole statement
holding the call is formatted in place: under a `column_limit`, `x = add_number(a3);` whose arguments
do not fit after the `=` breaks after the `=`, as formatting the file would.

```toml
[autofunc]
indent_size = 4
use_named_arguments = true
```

| Section | Option | Default | Description |
|---------|--------|---------|-------------|
| `autofunc` | `indent_size` | `4` | Indent for multiline argument lists. Does not follow `[format].indent_size` (default `2`), so set both if you want them to match |
| `autofunc` | `use_named_arguments` | `true` | Generate `.arg(value)` instead of positional arguments |
