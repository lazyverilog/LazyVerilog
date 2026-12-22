# AutoInst

**Code action.** Fills in the port connections of a module instance. Put the cursor on an
instance with missing or incomplete connections.

```systemverilog
// before
m_fifo u_fifo ();

// after AutoInst
m_fifo u_fifo (
    .i_clk   (i_clk  ),
    .i_rst_n (i_rst_n),
    .i_data  (i_data ),
    .o_data  (o_data )
);
```

The module must be defined in the current file or the [filelist](../design/index.md).

```toml
[autoinst]
use_named_arguments = true
```

| Section | Option | Default | Description |
|---------|--------|---------|-------------|
| `autoinst` | `use_named_arguments` | `true` | Generate `.port(signal)` instead of positional connections |

## Positional connections

With `use_named_arguments = false` the connections are written in the order of the module's port list,
laid out by the [formatter](../formatter/options.md):

```systemverilog
// before
m_fifo u_fifo (.i_data(wr_data));

// after AutoInst
m_fifo u_fifo(
  i_clk,
  i_rst_n,
  wr_data,
  o_data
);
```

- Connections you already wrote are kept, named or positional, whole expressions included, and named
  ones move to the position of their port. A port you left open (`.o_data()`, or a blank between two
  commas) stays open. Comments move with their connection.
- `.*` becomes the signals named like the ports.
- Only the connections change. Parameters, attributes, array dimensions and the other instances of the
  statement stay.

A positional list that is wrong still compiles, so when the order is not certain nothing is changed.
The menu then shows `AutoInst: no positional connections for m_fifo: <reason>`; choose it to read the
whole reason in a message. That happens when:

- the port list contains an `` `ifdef `` or an `` `include ``, or an `` `ifdef `` chooses between two
  declarations of the module;
- the module's header has a syntax error or an unknown macro, lists a port twice, or does not list every
  port (`module m();` with the ports declared in the body: run [AutoArg](../autoarg/index.md) first);
- the module is declared in several files of the project with different ports;
- a port you did not connect has no name (`module m (a[3:0]);`);
- the instance is incomplete or has a syntax error, mixes named and positional connections, connects a
  port twice or one the module does not have, or has more connections than ports;
- there is an `` `ifdef ``, an attribute, or a macro that writes more than one expression, between the
  connections;
- the port has a default value and `.port()` or `.*` would no longer mean the same: a blank position
  takes the default, `.port()` does not.

[AutoWire](../autowire/index.md), [Connect](../connect.md) and inlay hints read named connections
only. Run AutoWire while the connections are still named. `[lint.instance].module_instantiation_style =
"named"` warns about positional instances.
