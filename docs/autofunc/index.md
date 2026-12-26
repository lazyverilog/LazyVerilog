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

The call can be an argument of another call, a part of an expression or in the condition of an `if`.
Comments in the call are kept.

When something in the call would be lost, the action has no edit and its title says why:

- The call has more arguments than the function, a name the function does not have, or two arguments for
  one parameter: there is no place for them.
- Something stands behind the `(` and the `)` is missing: it can be the next statement, not an argument.
- A directive such as `` `ifdef `` stands between the arguments, or one macro makes several of them: which
  arguments there are depends on the macro.
- There is a syntax error between the arguments, or an attribute (`f (* a *) (1)`).

There is no action at all:

- On `new`: the call does not say which class it is of.
- On a name without parentheses inside an expression, such as `x = add_number;`: it can be a variable.
  A task alone on its statement, `add_number;`, has the action.
- On an unfinished name with code on the next line: `add_number` above `y = 1;` reads as a declaration
  of `y`. Type the `(` first.
- On a call inside the arguments of a macro that is not defined: what the macro makes of it is unknown.
  Check that the file defining the macro is found.
- On a declaration, a comment, a string, or code that an `` `ifdef `` leaves out: there is no call.
- On a function without parameters, or one that is in no open file.

The result is laid out by the [formatter](../formatter/options.md#format-function-call) and breaks where
your function-call `layout` does, so formatting the file again leaves it as it is. The lines of the statement
holding the call are formatted with it (of an `if`, those of its condition): under a `column_limit`,
`x = add_number(a3);` whose arguments do not fit after the `=` breaks after the `=`, as formatting the
file would.

```toml
[autofunc]
indent_size = 4
use_named_arguments = true
```

| Section | Option | Default | Description |
|---------|--------|---------|-------------|
| `autofunc` | `indent_size` | `4` | Indent for multiline argument lists. Does not follow `[format].indent_size` (default `2`), so set both if you want them to match |
| `autofunc` | `use_named_arguments` | `true` | Generate `.arg(value)` instead of positional arguments |
