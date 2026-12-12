# Contributing to Darkfield

Thank you for your interest. Please read the licensing note below before
opening a pull request.

## License of contributions (required)

Darkfield is released under the Apache License 2.0 (see `LICENSE`).
Contributions are accepted under the same license and no other terms: as
described in section 5 of that license, any contribution you intentionally
submit is licensed under the Apache License 2.0, without additional terms or
conditions. You keep the copyright in your contribution. We do not accept
contributions under other terms.

Add a `Signed-off-by:` line to each commit, using `-s` with `git commit`.
Pull requests with commits that lack it cannot be accepted:

    git commit -s -m "your message"

The sign-off certifies the
[Developer Certificate of Origin](https://developercertificate.org/): you wrote
the change, or you otherwise have the right to submit it under the project's
license. It also certifies that you understand and agree that the project
and your contribution are public, and that a record of the contribution,
including all personal information you submit with it and your sign-off, is
kept indefinitely and may be redistributed consistent with this project or the
open source license(s) involved.

If you cannot agree to these terms, please open an issue describing the change
instead of a pull request. A clear bug report is useful and carries no
licensing complications.

## How changes are accepted

This repository is a published copy of the project, and development happens
elsewhere. The maintainers may re-apply an accepted change themselves instead
of merging your pull request directly. It then appears in a later update of
this repository. The sign-off on the commits in your pull request is your
certification under the Developer Certificate of Origin, even when the change
is re-applied. The maintainers will credit you in the release notes. Please open an issue first for anything
larger than a bug fix.

## Building and testing

```bash
git clone --recursive https://github.com/JerryFlyTiger/darkfield.git
cd darkfield
# if you cloned without --recursive:
git submodule update --init
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build
```

You need Linux or macOS (Windows is not supported), CMake 3.28 or newer,
Python 3 and a C++20 compiler (at least GCC 11, clang 17 or Xcode 16.4, the
minimums slang supports). The first
configure downloads slang's dependencies from GitHub, so it needs network
access. To run one group
of tests, use a Catch2 tag, for example:

```bash
./build/tests/darkfield_tests "[config_db]"
```

## What a good change looks like

- Write a failing test first, then the code. A feature without a test is not
  finished.
- Keep each check in its own file under `src/analysis/`, one kind of diagnostic
  per file.
- Fixtures under `tests/fixtures/` should be minimal and written for this
  project. Do not copy code from other projects into them.
- Do not modify the submodules under `third_party/`.
- For general language-server features that are not specific to UVM, consider
  contributing to
  [slang-server](https://github.com/hudson-trading/slang-server) instead.
