# Darkfield

Static analysis for UVM testbenches, built on the
[slang](https://github.com/MikePopoloski/slang) SystemVerilog front end.

Darkfield looks at the places where UVM conventions go wrong silently, starting
with `uvm_config_db`, and reports them without running a simulation. It has two
front ends over the same model:

- `darkfield-lsp`: a language server proxy for editors.
- `darkfield-mcp`: an MCP server for AI agents and other tools.

**Status: early development.** Only the `uvm_config_db` checks listed below
exist so far.

_Darkfield is an independent project and is not affiliated with or endorsed by
Accellera Systems Initiative._

## Why

When `uvm_config_db#(T)::get` is called with a different type than the matching
`set`, UVM does not complain: `get()` just returns 0. For example:

```systemverilog
// somewhere: uvm_config_db#(byte)::set(null, "*", "threshold", 8'd5);
function void my_env::build_phase(uvm_phase phase);
  int cfg_value;
  void'(uvm_config_db#(int)::get(this, "", "threshold", cfg_value));
  // cfg_value stays 0 and nothing tells you why.
endfunction
```

Darkfield reports this as:

```
CFGDB-001  error  uvm_config_db field "threshold" is get as int but is only set as byte
```

Analysis works without a top-level module, because testbench files are often
not under any top.

## What it checks

| Code | Severity | What it reports |
|---|---|---|
| CFGDB-001 | error | A `field_name` that is get with a type that matches none of its `set` types. Two class types are only compared when they are the same generic class or one derives from the other; two virtual interface types only when they use the same interface; a class and a virtual interface are never compared. A get type that no `set` type is compared with is treated as a different setting and is not reported. All other types (integers, strings, structs and so on) are always compared. For every kind of type, when one get call has several types (for example a generic class specialized more than once), a `set` that matches one of them is not used against the others |
| CFGDB-004 | warning | A `field_name` containing a wildcard or `/regex/`; the field name is matched exactly, so it will never match a pattern |
| CFGDB-005 | warning | A `get()` whose `inst_name` contains a wildcard or `/regex/`; on the get side that is a literal character, not a pattern |

Results depend on the files you give the compiler: a `set` in a file that is
not part of the compilation cannot be seen.

To silence a diagnostic, put `darkfield: ignore CFGDB-005` (codes separated by
spaces or commas; no code means every Darkfield diagnostic) in a comment on
the same line, or in a comment that fills the whole line directly above. You
can also list codes in
`disabledChecks` in the configuration (see below).

## Building

Requirements: Linux or macOS (Darkfield uses POSIX APIs and does not build on
Windows), CMake 3.28 or newer, a C++20 compiler (at least GCC 11, clang 17 or
Xcode 16.4, the minimums slang supports), Python 3 (used by slang's build), and
git. The first `cmake` configure downloads slang's
dependencies from GitHub, so it needs network access.

```bash
git clone --recursive https://github.com/JerryFlyTiger/darkfield.git
cd darkfield
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

If you cloned without `--recursive`, run `git submodule update --init`.

The executables are `build/src/darkfield-lsp`, `build/src/darkfield-analyzer`
and `build/src/darkfield-mcp`. Run the tests with:

```bash
ctest --test-dir build
```

## Using it

### As a language server (`darkfield-lsp`)

`darkfield-lsp` sits in front of
[slang-server](https://github.com/hudson-trading/slang-server). It starts
slang-server as a child process and forwards messages unchanged. It adds its own
diagnostics, and it adds `uvm_config_db` key completion at `field_name` and
type-argument positions. A completion lists the keys that were `set` elsewhere
in the compilation when you are writing a `get`, and the reverse, and shows the
type each key was set with. If the analysis process dies, the forwarding keeps
working and completion falls back to slang-server's own results.

Point your editor's language server command at `darkfield-lsp` instead of
slang-server:

```bash
darkfield-lsp --slang-server /path/to/slang-server
```

- `--slang-server PATH`: the slang-server executable. Without it, `slang-server`
  is looked up on `PATH`.
- `--uvm-src DIR`: the `src` directory of a UVM library checkout (after a
  recursive clone, `third_party/uvm/src` in this repository). Without a
  `.darkfield.json`, Darkfield compiles the open documents together with
  `uvm_pkg.sv` from this directory.
- `--analyzer PATH`: the `darkfield-analyzer` executable. By default it is
  taken from the same directory as `darkfield-lsp`, otherwise from `PATH`.
- `--no-analyzer`: forward to slang-server only.
- Arguments after `--` are passed to slang-server.

If a `.darkfield.json` exists in the workspace root, it defines the compilation
instead. Relative paths are resolved against the workspace root. When this file
exists, the UVM library is not added automatically, so list it yourself.

```json
{
  "files": ["tb/env.sv"],
  "libraryFiles": ["/path/to/uvm/src/uvm_pkg.sv"],
  "includeDirs": ["/path/to/uvm/src"],
  "defines": ["UVM_NO_DPI"],
  "disabledChecks": ["CFGDB-005"]
}
```

`libraryFiles` marks files as library code. Calls inside library files are
labelled as library, not user code, so Darkfield does not blame you for them.
Put the UVM library there. After a recursive clone, `third_party/uvm/src` in
this repository is the UVM source, so `/path/to/uvm/src` can point at it.

### As an MCP server (`darkfield-mcp`)

`darkfield-mcp` speaks MCP over stdin/stdout. For example, with Claude Code:

```bash
claude mcp add darkfield -- /path/to/darkfield/build/src/darkfield-mcp
```

It provides two tools. Both accept the same arguments: `files` (required),
`includeDirs`, `defines`, `libraryFiles` and `disabledChecks`. Only
`darkfield.analyze` uses `disabledChecks`; `darkfield.config_db_map` accepts it
and ignores it. Relative paths in `files` are relative to the server's working
directory.

- `darkfield.analyze`: runs the checks above and returns the diagnostics. It
  also returns slang's own compile errors, so "the files did not compile" is
  distinguishable from "no UVM problems found".
- `darkfield.config_db_map`: returns every `uvm_config_db#(T)::set/get` call
  with its field name, instance name, type, source location and whether it
  comes from user or library code. This is the model itself, not a diagnostic.
  A field or instance name that cannot be folded to a constant is `null`, not
  an empty string, because the empty string has its own meaning in UVM.

Example arguments:

```json
{
  "files": ["/path/to/my_env.sv"],
  "libraryFiles": ["/path/to/uvm/src/uvm_pkg.sv"],
  "includeDirs": ["/path/to/uvm/src"],
  "defines": ["UVM_NO_DPI"]
}
```

## License

Apache License 2.0. See [LICENSE](LICENSE) and [NOTICE](NOTICE). Licenses of
the components Darkfield builds on are listed in
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md). Contributions are
welcome; see [CONTRIBUTING.md](CONTRIBUTING.md).
