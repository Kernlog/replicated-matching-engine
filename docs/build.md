# Building

Buck2 builds and tests the project; CMake stays as a second, independent build. Every pull request that
changes code or a toolchain has to pass it with gcc, and `cross-check.yml` runs the rest of it once a day.

```sh
tools/buck2 build //...                                   # everything this platform supports
tools/buck2 test //tests/...                              # every test
tools/buck2 test --target-platforms //buck2:tsan //tests/...   # or :asan, :fuzz
tools/buck2 run //tools:sim -- --seeds 1..100
tools/buck2 tidy                                          # clang-tidy on every file
```

`release` is optimized without link-time optimization, which keeps a small edit to about a second
instead of most of a minute. `lto` adds it, for binaries that ship or are benchmarked; CI tests both.
Outside `lto`, third-party code that nothing waits for, such as option parsing, is not optimized, and each
library is compiled as one file.
The image and every [release](release.md) are `lto`, built without the cache on the toolchain the
`Dockerfile` pins.

`tools/buck2` downloads a pinned Buck2 and, on Linux, a pinned clang, both checked by hash. There it
also needs zstd and the packages `tools/llvm.py packages` prints, for Ubuntu 24.04, and clang-tidy-18
for `tidy`. On macOS it uses the system's clang; `//...` covers the engine, consensus and the
simulator, and skips what uses Linux system calls.

## Layout

| Path | Contents |
|---|---|
| `buck2/toolchains/BUCK` | the compiler, and the flags of each mode |
| `buck2/BUCK` | the modes (`release`, `lto`, `asan`, `tsan`, `fuzz`) and where actions run |
| `buck2/cxx.bzl` | `rme_cxx_library`, `rme_cxx_binary`, `rme_cxx_tests`: our warnings, precompiled headers and cache policy |
| `tools/tidy.bxl` | the clang-tidy action of each source file |
| `third_party/BUCK` | the releases vcpkg's baseline uses, pinned by content, without its patches |
| `*/BUCK` | targets; a header is visible only to targets that depend on the one that owns it |

The headers of gtest and asio are precompiled for the targets that name them as `pch`.
That can hide a missing include, so clang-tidy and CMake build without. So does `lto`, except for tests.

## The compiler

`tools/llvm.py` is the one place that names the Linux compiler: LLVM's own release of clang, which
LLVM builds with profile feedback, so it compiles faster than the distribution's build. It fetches the
6% of the archive we need into `~/.cache/rme-llvm`, once, and prints where that is. The C and C++
libraries stay the system's.

- `RME_CXX=clang++-18 tools/buck2 ...` builds with the distribution's clang instead
  (`clang-18 libclang-rt-18-dev lld-18 llvm-18`), for example when LLVM's cannot be fetched.
- To move to another release, download its `LLVM-VERSION-Linux-X64.tar.xz` and the `.jsonl` beside it
  from LLVM's GitHub releases and run `tools/llvm_pin.py VERSION ARCHIVE`, which checks that LLVM built
  the archive and prints four values. Put them into `tools/llvm.py`, and correct `PACKAGES` there if
  the new tools load other libraries.
- CMake builds and clang-tidy stay on clang 18, and CMake builds with gcc 13 too, so the code has to
  compile without warnings on all three.

## The cache

Buck2 keys each action by its command and the contents of its inputs, so any machine that ran the
same action can supply the result. Any server that speaks the Remote Execution API works:

```sh
bazel-remote --dir ~/.cache/rme-build-cache --max_size 5 --grpc_address 127.0.0.1:9092
```

`.buckconfig` looks for it at `127.0.0.1:9092`; point `[buck2_re_client]` elsewhere in
`.buckconfig.local`. What keeps it safe:

- **A new toolchain gets new keys.** Commands name their tools but a key does not cover what those
  tools are, so `tools/toolchain.sh` lists them with the libraries that hold their code, the system
  headers and every file a link reads, and `tools/buck2` puts a hash of that list into every compile,
  link and cached test run. Plain `buck2` passes no hash and gets no cache.
  In CI the libraries are those of the runner's image, so an image with newer ones builds everything
  once.
- **A header edit recompiles only what read the header.** A compile also stores the list of headers it
  read. Pull requests set `RME_DEP_FILES=on` and take its object if those are unchanged; `main` does
  not, so it compiles whatever changed itself. Such a list cannot show a new header that an include
  would now find first, so the names of all headers a file can see are part of its command, and
  `tools/check_dep_files.py` tries the ways that can happen. This needs the macros in `buck2/cxx.bzl`.
- **The environment stays out.** Compilers read variables such as `CPATH`, which no key covers, so
  `tools/buck2` starts its own daemon with a fixed environment.
- **Build actions have no network** on Linux, so none can fetch what its key does not name.
  `//tests/sandbox:no_network` is an action that tries. Tests marked `deterministic = False` keep it.
- **A missing cache costs nothing.** Buck2 waits forever for a server that does not answer, so
  `tools/buck2` greets it first and builds without a cache if it stays silent. If the server dies
  during a build, interrupt it and set `RME_CACHE=off`.
- **Only `main` writes in CI.** Pull requests read what `main` built. Every job downloads the whole
  cache, so `tools/trim_cache.py` leaves only what `main`'s last build used, and `main` saves it only if
  that changed.
- **A pull request can deceive only itself.** It also keeps what it built, for its own later runs. GitHub
  shows that to no other pull request and not to `main`. A false result planted by an earlier commit, such
  as the pass of a test that fails, would turn a check green, and no diff would show it. So one from a fork
  keeps nothing, and for the others `main` finds it: it builds and tests whatever it lacks again after the
  merge. Releases read no cache at all.
- **Keys are checked every night, in every mode.** `tools/check_reproducible.sh MODE` builds `//...`
  here and again through remote execution, in a container that holds the toolchain and nothing else
  (`buck2/worker`). An action that uses something it does not declare fails there, or gives another
  output. The check also fails if a compile or a link read a file outside the tree that
  `tools/toolchain.sh` does not list. It needs Linux and docker; with `--local` the second build runs
  in another directory of the same machine, which finds less.

## Tests

`rme_cxx_tests` makes one binary per file, so an edit reruns only the tests it can affect. Each
group says whether it is `deterministic`:

- `True`: the result depends only on the binary (engine, codec, consensus, simulator). The run is a
  build action, so a pass may come from the cache; a failure is never cached.
- `False`: it uses real sockets, disks, threads or clocks. It runs every time, four
  at once in CI and under `ctest`, so a busy machine must not fail it: no test may rely on a timeout
  that a starved disk or CPU can reach.

A pull request in CI does not run a `False` test again if it left the test's binary, the files the
rule declares and the toolchain as they were on `main`: `tools/record_passes.py` puts each pass of
`main` into the cache, since Buck2 looks test runs up there but never uploads one. A failure is never
recorded, and `main` itself runs every test every time. A key does not cover the kernel, the machine
or its load, and no pull request changes those. A file a test reads must be declared, or a change to
it goes unnoticed.

Tests do not see your environment. To replay a seed, run the binary:
`RME_SEED=7 tools/buck2 run //tests/engine:differential_test_bin`.

A flaky test is a bug in the test or the code and is fixed, not retried. The `stress` workflow
looks for them every night: it runs each `real_io` test many times beside copies of itself, on a
normal machine and with little CPU or a slow disk, and reports failures, the rate, and the highest
rate that so many runs cannot rule out (95%, about 3/n when none of n failed). To check one test, or
to prove a fix under the condition that broke it:

```sh
tools/stress.py run --condition cpu --only Client. --minutes 5 --out /tmp/stress
tools/stress.py report /tmp/stress
```

## clang-tidy

`tools/buck2 tidy` checks every file `//...` compiles, with the flags of its compile and one action
per file. A pass comes from the cache until an input changes: the source, a header of a library it
depends on, a flag, the toolchain, or

- a `.clang-tidy` in the file's directory or above it, one that is added later included
- clang-tidy itself, the libraries it loads and its built-in headers

A finding fails the build and is never cached. Buck2's own C++ rules can run clang-tidy too, but
their key leaves out `.clang-tidy`, so a pass would outlive a stricter configuration;
`tools/tidy.bxl` runs their wrapper with their compile command and adds the missing inputs.

As with compiles, a check also stores which headers it read, and a pull request takes its pass if those
are unchanged. One limit: headers are read through `buck-out`, so naming rules for them come from the
root `.clang-tidy` only; other checks follow the source file.

## Where build time goes

A pull request that can change build times gets a comment comparing its build with its base: a clean build with an empty and
a full cache, a build with nothing changed, and a change to a header everything includes. It shows
the slowest actions and the longest chain of dependent ones, which more cores cannot shorten. The `build-profile` artifact has the raw material; open it in
[Perfetto](https://ui.perfetto.dev):

- `*.trace.json.gz`: the timeline of each build
- `*.compile.trace.json`: a flame graph of each of the slowest compiles, by header and template

The same locally, with a cache running:

```sh
tools/build_profile.sh /tmp/profile && python3 tools/build_report.py /tmp/profile
```

For one build, `tools/buck2 log what-ran` lists its commands and `tools/buck2 log critical-path` its
critical path. Buck2's critical path includes time spent queueing for a core; the report's does not.

## Falling back to CMake

`cmake --preset release && cmake --build --preset release` needs none of the above. CI builds and
tests with both, and checks that they agree on the book hash after replaying 10M commands. Clang, the
sanitizers and clang-tidy run under CMake once a day only, since Buck2's jobs run the same tests. CMake's
`release` is Buck2's `lto`.
