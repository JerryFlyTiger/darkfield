# Third-party licenses

Darkfield itself is licensed under the Apache License 2.0 (see `LICENSE` and
`NOTICE`). This file lists the third-party components it builds against or
launches. The repository contains only references to the submodules below, not
their contents. When you initialize them (`git submodule update --init`), each
one comes with its own license files, which apply to that component.

## Git submodules (`.gitmodules`)

| Component | Path | License | License file in the submodule | Use |
|---|---|---|---|---|
| [slang](https://github.com/MikePopoloski/slang) | `third_party/slang` | MIT | `LICENSE` (Copyright (c) 2015-2026 Michael Popoloski) | Linked as a library (SystemVerilog front end) |
| [uvm-core](https://github.com/accellera-official/uvm-core) | `third_party/uvm` | Apache-2.0 | `LICENSE.txt`, plus attributions in `NOTICE.txt` | Parsed as input by the analyzer; not linked into the executables |
| [Catch2](https://github.com/catchorg/Catch2) | `third_party/catch2` | BSL-1.0 | `LICENSE.txt` | Test framework, used only to build the tests |
| [nlohmann/json](https://github.com/nlohmann/json) | `third_party/json` | MIT | `LICENSE.MIT` (Copyright (c) 2013-2025 Niels Lohmann) | Linked (header-only) for JSON parsing |

Notes on files inside the submodules that carry other licenses:

- **slang** contains a `LICENSES/CC-BY-SA-3.0.txt`. slang's `REUSE.toml`
  assigns that license to a single file, `docs/cppreference-doxygen-web.tag.xml`,
  which is documentation tooling data. Darkfield does not build, link or
  redistribute it. The same `REUSE.toml` lists four bundled headers under
  other licenses: `external/boost_unordered.hpp` and
  `external/boost_concurrent.hpp` (BSL-1.0), `external/expected.hpp`
  (BSL-1.0), and `external/BS_thread_pool.hpp` (MIT).
- **slang's configure-time downloads.** With the options Darkfield sets, slang's
  CMake build fetches these projects from GitHub when you run `cmake`
  (`third_party/slang/external/CMakeLists.txt`). They are not part of this
  repository:

  | Component | Version | License | Use |
  |---|---|---|---|
  | [fmt](https://github.com/fmtlib/fmt) | 12.2.0 | MIT | Linked into slang |
  | [boost::regex](https://github.com/MikePopoloski/regex) (header-only, a fork of Boost.Regex) | boost-1.91.0 | BSL-1.0 | Headers used by slang |
  | [mimalloc](https://github.com/microsoft/mimalloc) | 3.5.1 | MIT | Memory allocator linked into the executables |
  | [toml++](https://github.com/marzer/tomlplusplus) | 3.4.0 | MIT | Linked into slang (private dependency) |

  See each project's repository for its exact license text. Catch2, which
  slang can also fetch for its own tests, is not fetched because Darkfield turns
  slang's tests off.
- **nlohmann/json** contains a `LICENSES/GPL-3.0-only.txt`. Its
  `.reuse/dep5` assigns GPL-3.0-only to `tests/thirdparty/imapdl/*` only,
  which is part of that project's own test tooling. Darkfield uses only the
  headers under `include/nlohmann/`, and does not build or use that
  directory. (`include/nlohmann/thirdparty/hedley/hedley.hpp` carries an MIT
  SPDX header with copyright lines for Niels Lohmann and Evan Nemerson.
  `.reuse/dep5` assigns CC0 to `include/nlohmann/thirdparty/hedley.hpp`, a
  path that does not exist in the pinned version.)
- **uvm-core** is Apache-2.0; its `NOTICE.txt` carries copyright attributions
  from the contributing companies (AMD, Accellera Systems Initiative, and
  others). Apache-2.0 section 6 does not grant any right to use Accellera's
  trade names or trademarks.

## Run-time program (not linked, not included)

- **[slang-server](https://github.com/hudson-trading/slang-server)** (MIT).
  `darkfield-lsp` starts it as a separate child process and forwards LSP
  messages to it. Darkfield does not link against it and does not include its
  source. You install it yourself.

## Test fixtures

At the time of writing, the files under `tests/fixtures/` are written for this
project. No file there contains a copyright or license notice, and none was
copied from uvm-core or another project.
