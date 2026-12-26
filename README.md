<p align="center">
  <img src="data/img/app/familiar_256.png" alt="Familiar app icon" width="112">
</p>

<h1 align="center">Familiar</h1>

<p align="center">
  <strong>Every reference you need, on one board.</strong><br>
  A free, open source reference board for 2D and 3D artists.
</p>

<p align="center">
  <a href="https://familiar-app.net/">Website</a> ·
  <a href="https://familiar-app.net/download/">Download</a> ·
  <a href="https://familiar-app.net/docs/">Handbook</a> ·
  <a href="https://familiar-app.net/roadmap/">Roadmap</a> ·
  <a href="https://x.com/familiar_app">X</a> ·
  <a href="https://discord.gg/3672sNT5qA">Discord</a>
</p>

<p align="center">
  <a href="https://github.com/try-hard-factory/familiar/actions/workflows/build_cmake.yml?query=branch%3Amain"><img alt="main build" src="https://img.shields.io/github/actions/workflow/status/try-hard-factory/familiar/build_cmake.yml?branch=main&amp;label=main%20build"></a>
  <a href="https://github.com/try-hard-factory/familiar/actions/workflows/nightly.yml"><img alt="nightly" src="https://img.shields.io/github/actions/workflow/status/try-hard-factory/familiar/nightly.yml?branch=main&amp;label=nightly"></a>
  <a href="https://github.com/try-hard-factory/familiar/releases/latest"><img alt="latest release" src="https://img.shields.io/github/v/release/try-hard-factory/familiar"></a>
  <a href="https://github.com/try-hard-factory/familiar/releases"><img alt="downloads" src="https://img.shields.io/github/downloads/try-hard-factory/familiar/total"></a>
  <a href="LICENSE"><img alt="license" src="https://img.shields.io/github/license/try-hard-factory/familiar"></a>
</p>

<p align="center">
  <a href="https://github.com/try-hard-factory/familiar/issues"><img alt="issues" src="https://img.shields.io/github/issues/try-hard-factory/familiar"></a>
  <a href="https://github.com/try-hard-factory/familiar/discussions"><img alt="discussions" src="https://img.shields.io/github/discussions/try-hard-factory/familiar"></a>
  <a href="https://github.com/try-hard-factory/familiar"><img alt="stars" src="https://img.shields.io/github/stars/try-hard-factory/familiar?style=flat"></a>
  <a href="https://github.com/try-hard-factory/familiar/commits/main"><img alt="last commit" src="https://img.shields.io/github/last-commit/try-hard-factory/familiar?branch=main"></a>
</p>

<p align="center">
  <a href="https://discord.gg/3672sNT5qA"><img alt="Discord members" src="https://img.shields.io/badge/dynamic/json?url=https%3A%2F%2Fdiscord.com%2Fapi%2Fv10%2Finvites%2F3672sNT5qA%3Fwith_counts%3Dtrue&amp;query=%24.approximate_member_count&amp;label=Discord%20members&amp;logo=discord&amp;logoColor=white&amp;color=5865F2"></a>
  <a href="https://discord.gg/3672sNT5qA"><img alt="Join Discord" src="https://img.shields.io/badge/Discord-Join-5865F2?logo=discord&amp;logoColor=white"></a>
</p>

<p align="center">
  <a href="https://www.qt.io/"><img alt="Qt 6" src="https://img.shields.io/badge/Qt-6-41CD52?logo=qt&amp;logoColor=white"></a>
  <a href="https://en.cppreference.com/w/cpp/20"><img alt="C++20" src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&amp;logoColor=white"></a>
  <a href="https://github.com/try-hard-factory/familiar/releases/latest"><img alt="Linux and Windows; macOS coming soon" src="https://img.shields.io/badge/platforms-Linux%20%7C%20Windows%20%7C%20macOS%20soon-lightgrey"></a>
</p>

<p align="center"><sub>Linux · Windows · macOS (Apple Silicon) coming soon</sub></p>

---

## Video tutorials

### Full walkthrough

[![Preview of the Familiar walkthrough](docs/tutorial-preview.gif)](https://familiar-app.net/docs/#tutorial)

Watch the seven-minute walkthrough [on the website](https://familiar-app.net/docs/#tutorial)
or [download the MP4 from this repository](docs/tutorial.mp4).

### Always on top and click-through

[![Preview of Always on Top and click-through](docs/always-on-top-preview.gif)](https://familiar-app.net/docs/#always-on-top)

Watch the short tutorial [on the website](https://familiar-app.net/docs/#always-on-top)
or [download the MP4 from this repository](docs/always-on-top.mp4).

### Notes attached to images

[![Preview of attaching a note to an image](docs/notes-preview.gif)](https://familiar-app.net/docs/#pinned-notes)

Watch the short tutorial [on the website](https://familiar-app.net/docs/#pinned-notes)
or [download the MP4 from this repository](docs/notes.mp4).

### Groups and nested groups

[![Preview of creating nested image groups](docs/groups-preview.gif)](https://familiar-app.net/docs/#groups)

Watch the short tutorial [on the website](https://familiar-app.net/docs/#groups)
or [download the MP4 from this repository](docs/groups.mp4).

## Downloads

Builds are **not code-signed yet** — no Authenticode certificate on
Windows, no Developer ID on macOS, no GPG signatures on the Linux
packages. On Windows that means SmartScreen will step in on the first
run of a fresh download and report an unrecognised app from an unknown
publisher; getting past it takes **More info → Run anyway**. Nothing is
wrong with the file, it simply has no reputation and no publisher
identity behind it.

What you can check instead: every release download has a `.sha256sum`
next to it on the [releases page](https://github.com/try-hard-factory/familiar/releases).

A checksum proves the file arrived intact. It does not prove who built
it — that's what signing is for, and it's on the list.

## Roadmap

See [the roadmap](ROADMAP.md) for the product features we're exploring. The
order may change, and there are no promised release dates. Feature requests
are welcome on [GitHub](https://github.com/try-hard-factory/familiar/issues)
and [Discord](https://discord.gg/3672sNT5qA).

## Building

Requires CMake and Qt 6 with Widgets, Network, SQL, Test, Quick Widgets
and Quick 3D. Include Qt Shader Tools, Qt Quick Timeline and the Assimp
asset importer for the [3D canvas](docs/3d_canvas_prototype.md).
Build via `./build.sh`, not
a manual `cmake`/`make` invocation — it also links `./compile_commands.json`
to whichever mode you last built, for clangd/ccls.

```sh
./build.sh [mode] [compiler] [generator] [jobs] [--clean]
```

Every argument is optional and **order doesn't matter** — each is
recognised by what it is, not by where it sits:

| Argument | Values | Default |
|---|---|---|
| mode | `release` `debug` `asan` `coverage` | `debug` |
| compiler | `gcc` `clang` | whatever `/usr/bin/c++` points at |
| generator | `ninja` `make` | `ninja` if installed, else `make` |
| jobs | number `1`–`99`, e.g. `8` | `nproc` |
| `--clean` | — | off |

```sh
./build.sh                       # debug, default compiler
./build.sh release ninja
./build.sh debug clang ninja 8
./build.sh 4 asan --clean
```

Any other argument is rejected with `Invalid flag <...>` and exit code 1.

| Mode | Build dir | What it is |
|---|---|---|
| `release` | `build/` | `RelWithDebInfo` |
| `debug` | `build_debug/` | `Debug` |
| `asan` | `build_asan/` | `Debug` + AddressSanitizer/UBSan |
| `coverage` | `build_coverage/` | `Debug` + `--coverage` instrumentation, forced onto a matched GCC/gcov pair regardless of the other modes' default compiler (see `build.sh`'s own comments — mixing GCC/Clang gcov output isn't supported) |

Naming a compiler explicitly appends a suffix — `./build.sh debug clang`
builds in `build_debug_clang/` and leaves `build_debug/` alone. Both
trees then coexist, so switching back and forth costs nothing: CMake
caches the compiler in its own config and never re-checks it, so sharing
one directory would force a full rebuild on every switch.

Picking a compiler here affects only that one build — it doesn't touch
`update-alternatives` and needs no `sudo`. For the machine-wide default
instead, see [Switching the system compiler](#switching-the-system-compiler).

`--clean` wipes that build directory first and reconfigures from scratch
(needed when switching generator, or if a build is stuck).

CMake can't change generator inside an existing build tree. A directory
configured before Ninja became the default keeps using Make, with a note
saying so — only an *explicit* `ninja`/`make` that the tree can't satisfy
is an error, and `--clean` is then the fix.

The first configure of any mode needs network access once, to fetch
GoogleTest via `FetchContent` (see [Tests](#tests) below) — after that
it's cached and configures offline.

### Switching the system compiler

Changes the machine-wide default rather than one build, so most of the
time `./build.sh debug clang` is what you actually want.

```sh
sudo ./switch-compiler.sh clang        # newest installed clang
sudo ./switch-compiler.sh gcc 13       # a specific major version
./switch-compiler.sh                   # lists what's installed
```

Repoints `cc`/`c++` via `update-alternatives`, plus the toolchain's own
pair — `gcc`/`g++` or `clang`/`clang++`. Those are six independent
alternatives groups: setting only `cc`/`c++` leaves `gcc -v` / `clang -v`
reporting the old version, and anything invoking the compiler by name
silently gets it. The script prints all six afterwards, so a mismatch is
visible rather than lurking.

Build directories configured before the switch keep using whatever
compiler CMake resolved on their first configure — it caches the path and
never re-checks. Reconfigure with `./build.sh <mode> --clean` afterwards.

Note that `c++` resolving to a path ending in `clang` is correct, not a
mistake: `clang++` is a symlink to the same binary, which picks C or C++
mode from the name it was invoked as.

## Tests

The GoogleTest suite is linked directly into the `familiar` binary
itself (every build mode, not just `coverage`) rather than a separate
test executable. Run it with a `-t` flag in place of the normal GUI
startup:

```sh
./build.sh debug
build_debug/familiar -t
```

Standard GoogleTest flags work too (`--gtest_filter=...`,
`--gtest_list_tests`, ...). Test sources live under `tests/`, listed in
`tests/FamiliarTestsEmbed.cmake` — add a new `list(APPEND FamiliarTestsSrc ...)`
entry there when adding a test file, no need to touch `src/CMakeLists.txt`.

## Coverage

```sh
./coverage.sh
```

Builds the `coverage` mode, runs `familiar -t`, and renders an HTML lcov
report to `coverage_reports/html/index.html`. Requires `lcov`/`genhtml`
on `PATH` (`sudo apt install lcov` on Debian/Ubuntu).

## Formatting

```sh
./format.sh           # rewrite in place
./format.sh --check   # report only, non-zero exit if anything differs
```

Uses [`.clang-format`](.clang-format) at the repo root over `src/` and
`tests/`.

## Telemetry

An anonymous counter of installs and launches, off the wire entirely
unless every one of four conditions holds — see
[`src/telemetry/telemetry.h`](src/telemetry/telemetry.h). The server that
receives it lives in its own repository,
[try-hard-factory/familiar-web](https://github.com/try-hard-factory/familiar-web),
so building the app never pulls an HTTP framework in and a distribution
maintainer packaging it never builds one.

At most once a day, two things are sent:

```json
{"schema": 1, "install_id": "<random uuid>", "version": "0.0.17"}
```

That is the whole payload, verified by capturing a real request. No file
names, no images, no canvas contents. `Accept-Language` and `User-Agent`
are overwritten with fixed values, because Qt otherwise fills the former
in from the system locale.

The install id is a UUID in its own file next to `settings.json`, **not**
a key inside it: `SettingsHandler::import_settings_from()` replaces the
whole document, so an id stored there would be overwritten by someone
else's when they import their settings, and two machines would report as
one install. The file is created on the first report that actually
happens, so declining leaves no identifier on disk at all.

### Turning it off

| How | Scope |
|---|---|
| the first-run dialog's checkbox | permanent, stored in settings |
| Settings → Performance → Send Anonymous Usage Count | permanent |
| `DO_NOT_TRACK=1` in the environment | that run |
| `--no-telemetry` | that run |
| `-DFAMILIAR_TELEMETRY=OFF` at configure time | compiled out entirely |

`DO_NOT_TRACK` follows the [Console Do Not Track](https://consoledonottrack.com)
convention — a proposal rather than a standard, and with no enforcement
behind it, but it costs one lookup to honour.

### Build options

| Option | Default | Effect |
|---|---|---|
| `FAMILIAR_TELEMETRY` | `ON` | compile the feature in at all |
| `FAMILIAR_TELEMETRY_DEFAULT_ON` | `ON` | first-run checkbox starts ticked |
| `FAMILIAR_TELEMETRY_URL` | `https://familiar-app.net/v1/launch` | endpoint; empty means nothing is ever sent |

Official builds use the public endpoint after the user accepts the first-run
consent dialog. Override it at CMake configure time, or at runtime with
`--telemetry-url` or `FAMILIAR_TELEMETRY_URL`, to aim a development build
at a local server:

```sh
# in a clone of familiar-web:
cd backend && ./build.sh release && ./build/familiar-telemetry --port 8099 &

# here:
build/familiar --telemetry-url http://127.0.0.1:8099/v1/launch
```

That repository's `backend/README.md` has the longer version of this
check, including reading the counts back out afterwards.

## Static analysis

```sh
./tidy.sh naming   # only readability-identifier-naming — minutes
./tidy.sh          # everything except clang-analyzer-* (default)
./tidy.sh full     # everything, clang-analyzer-* included — 15-20+ min
./tidy.sh naming --fix   # apply clang-tidy's own fixits
```

Runs clang-tidy over this project's own sources using
[`.clang-tidy`](.clang-tidy), writes a timestamped log, and prints a
summary grouped by check and by file. Needs `compile_commands.json`,
which `./build.sh` links automatically.

`clang-analyzer-*` is what makes a run long — it does whole-path,
cross-procedural analysis and dominates the runtime, hence the default
excluding it.

Counts are deduplicated in the summary: a header is re-analysed for every
`.cpp` that includes it, so the raw hit count overstates the real work
several times over.

### Naming conventions

Encoded in `.clang-tidy`, so they're checkable rather than folklore:

| Kind | Style | Example |
|---|---|---|
| Functions, methods | `snake_case` | `add_queued_items()` |
| Overrides of Qt virtuals | `camelCase` (forced by Qt) | `paintEvent()` |
| Private/protected members | `camelCase_` | `imageImportWorker_` |
| Parameters, locals | `camelCase` | `knownMaximum` |
| Types, classes, `enum class` values | `PascalCase` | `ProgressDialog`, `TooLarge` |
| Constants | `kPascalCase` | `kLargeImageMaxDimension` |

The rule is *functions are actions, data is data* — not "ours vs Qt":
members are ours too and are `camelCase_`.

Methods overriding a Qt virtual are exempt automatically — clang-tidy
skips any method that overrides a base declaration, since renaming one
would break the override rather than fix a name.

Public members are deliberately unchecked. The trailing underscore marks
"state owned by an object", which is wrong for a plain aggregate
(`LoadedImage{image, bytes}`), and clang-tidy can't tell an aggregate
from a class with behaviour.

### Compiler warnings

The flag set lives in
[`cmake/CompilerWarnings.cmake`](cmake/CompilerWarnings.cmake) and
applies to the `familiar` target only — vendored submodules under
`include/` are compiled as `SYSTEM` headers so their findings stay out of
the way.

`-Werror` (`/WX` on MSVC) is **on by default**, for every compiler — a
warning nobody is forced to look at is a warning that accumulates.

## Support the Project

If Familiar is useful to you, you can support its development in any way
that works for you:

[![Support on Lava.top](https://img.shields.io/badge/Lava.top-Support-8B5CF6)](https://app.lava.top/familiar-app)
[![Support on Boosty](https://img.shields.io/badge/Boosty-Support-F15B2A)](https://boosty.to/familiarapp/donate)

- **USDT (ERC-20):** `0x26f7cCD90354DBfcAF682138c3C5551eDBB7cE66`
- **Bitcoin (BTC):** `bc1qc7a4f7duhhruuhd98rypzlrwry3yy270033pqf`
- **Solana (SOL):** `Be4HFZ5Drf3dW3RhWT1Tk5ZkJhFgbSUducvoT6eGo6SN`
