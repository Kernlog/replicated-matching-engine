load("@prelude//cxx:cxx_toolchain_types.bzl", "CxxToolchainInfo")
load("@prelude//cxx:preprocessor.bzl", "cxx_inherited_preprocessor_infos", "cxx_merge_cpreprocessors")

_WARNINGS = [
    "-Wall",
    "-Wextra",
    "-Wpedantic",
    "-Wconversion",
    "-Wsign-conversion",
    "-Wshadow",
    "-Wnon-virtual-dtor",
    "-Wold-style-cast",
    "-Wimplicit-fallthrough",
    "-Werror",
]

def _use_pch(pch):
    # clang-tidy takes what a precompiled header declares for our code, so tools/buck2 tidy goes without.
    if not pch or read_config("rme", "pch", "true") == "false":
        return []
    return ["-Xclang", "-include-pch", "-Xclang", "$(location {})".format(pch)]

def _common(pch = None, **kwargs):
    return {
        # The prelude's C++ rules never upload to the cache unless the target asks.
        "allow_cache_upload": True,
        # What ships goes without: a precompiled header moves initializers and functions around.
        "compiler_flags": _WARNINGS + select({
            "DEFAULT": _use_pch(pch),
            "//buck2:mode-lto": [],
        }),
        "visibility": ["PUBLIC"],
    } | kwargs

# For code that needs Linux or its standard library; elsewhere //... skips it and its dependents.
LINUX_ONLY = select({
    "DEFAULT": ["prelude//:none"],
    "prelude//os:linux": [],
})

# For code that replaces operator new, as the sanitizers do themselves.
NO_SANITIZERS = select({
    "DEFAULT": [],
    "//buck2:mode-asan": ["prelude//:none"],
    "//buck2:mode-fuzz": ["prelude//:none"],
    "//buck2:mode-tsan": ["prelude//:none"],
})

# For actions that run what we built: it loads this machine's C and C++ libraries, so a result is only
# good for the toolchain they came with.
TOOLCHAIN_ID = attrs.default_only(attrs.string(default = read_config("rme", "toolchain_id", "")))

# A pull request sets it to take a real-IO test's pass from the cache. Buck2 looks test runs up there
# but never uploads one: tools/record_passes.py does, for main, which runs them all every time.
_REUSE_PASSES = read_config("rme", "reuse_passes", "false") == "true"

def _with_header_names(name, kwargs):
    """Puts the names of all headers a compile could find into its command, as a macro nothing uses.

    Buck2 reuses an object while the headers its compile read stay the same, and does not notice a new
    one that an include would now find first. tools/check_dep_files.py checks that this does.
    """
    # An include in quotes looks beside the source first, even for a file that no rule declares.
    names = {"preprocessor_flags": list(kwargs.get("headers", [])) + glob(["**/*.h", "**/*.hpp"])}
    if "exported_headers" in kwargs:
        names["exported_preprocessor_flags"] = list(kwargs["exported_headers"])
    target = "{}_{}".format(package_name().replace("/", "_"), name)
    return kwargs | {
        flag: kwargs.get(flag, []) + ["-DRME_{}_{}={}".format(flag, target, sha256(" ".join(sorted(found))))]
        for flag, found in names.items()
    }

def rme_cxx_library(name, **kwargs):
    native.cxx_library(name = name, archive_allow_cache_upload = True, **_common(**_with_header_names(name, kwargs)))

def rme_cxx_binary(name, **kwargs):
    native.cxx_binary(name = name, **_common(**_with_header_names(name, kwargs)))

def _pch_impl(ctx: AnalysisContext) -> list[Provider]:
    compiler = ctx.attrs._cxx_toolchain[CxxToolchainInfo].cxx_compiler_info
    headers = cxx_merge_cpreprocessors(ctx.actions, [], cxx_inherited_preprocessor_infos(ctx.attrs.deps))
    src = ctx.actions.write(ctx.label.name + ".hpp", ["#include <{}>".format(header) for header in ctx.attrs.headers])
    pch = ctx.actions.declare_output(ctx.label.name + ".pch")
    ctx.actions.run(
        # A precompiled header records absolute paths, which would tie its users' cached objects to
        # one directory. Clang trusts PWD if it names the current directory, and this name fits all.
        ["env", "PWD=/proc/self/cwd", compiler.compiler, compiler.compiler_flags, _WARNINGS]
        + [headers.set.project_as_args("args"), "-fpch-instantiate-templates", "-Xclang", "-fno-pch-timestamp"]
        + ["-x", "c++-header", "-c", src, "-o", pch.as_output()],
        category = "cxx_compile",
        identifier = src.short_path,
        allow_cache_upload = True,
    )
    # Clang looks for the original header again wherever the precompiled one is used.
    return [DefaultInfo(pch.with_associated_artifacts([src]))]

# The prelude's cxx_precompiled_header works for libraries only: binaries ignore it without a word.
# Who uses one has to depend on its deps too: Clang wants every header in it to be there.
rme_pch = rule(
    impl = _pch_impl,
    attrs = {
        "deps": attrs.list(attrs.dep()),
        "headers": attrs.list(attrs.string(), doc = "of deps only: a change to one recompiles every user"),
        "_cxx_toolchain": attrs.toolchain_dep(default = "toolchains//:cxx", providers = [CxxToolchainInfo]),
    },
)

def _gtest_impl(ctx: AnalysisContext) -> list[Provider]:
    binary = ctx.attrs.binary[RunInfo]
    command = [binary]
    if ctx.attrs.deterministic:
        # Buck2 only uploads what build actions do, never local test runs, so the run is an action
        # and the test prints its log. A failure fails the action, and failures are not cached.
        log = ctx.actions.declare_output("test.log")
        ctx.actions.run(
            ["sh", "-c", '"$1" > "$2" 2>&1 || { cat "$2" >&2; exit 1; }', "--", binary, log.as_output()],
            category = "gtest",
            env = {"RME_TOOLCHAIN_ID": ctx.attrs._toolchain_id} | ctx.attrs.env,
            allow_cache_upload = True,
        )
        command = ["cat", log]
    return [
        ctx.attrs.binary[DefaultInfo],
        binary,
        ExternalRunnerTestInfo(
            type = "gtest",
            command = command,
            default_executor = None if ctx.attrs.deterministic else CommandExecutorConfig(
                local_enabled = True,
                network_access = "all",
                remote_cache_enabled = _REUSE_PASSES,
                remote_enabled = False,
            ),
            env = {"RME_TOOLCHAIN_ID": ctx.attrs._toolchain_id} | ctx.attrs.env,
            labels = ctx.attrs.labels,
            run_from_project_root = True,
            supports_test_execution_caching = _REUSE_PASSES and not ctx.attrs.deterministic,
        ),
    ]

_gtest = rule(
    impl = _gtest_impl,
    attrs = {
        "binary": attrs.dep(providers = [RunInfo]),
        "deterministic": attrs.bool(),
        "env": attrs.dict(attrs.string(), attrs.string()),
        "labels": attrs.list(attrs.string()),
        "_toolchain_id": TOOLCHAIN_ID,
    },
)

def rme_cxx_tests(srcs, deps, deterministic, pch = "//tests:test_pch", shards = {}, **kwargs):
    """One gtest binary per source file, so an edit reruns only the files it can affect.

    deterministic: the result depends on nothing but the binary, so a pass may come from the cache.
    Tests that touch real sockets, disks, threads or clocks run every time, except in a pull request
    that did not change what they run.

    shards: by name, how many targets share out the tests of a file that would keep the others waiting.
    """
    for src in srcs:
        name = src.removesuffix(".cpp")
        rme_cxx_binary(
            name = name + "_bin",
            srcs = [src],
            deps = deps + ["//third_party:gtest_main"],
            compiler_flags = _WARNINGS + _use_pch(pch),
            **kwargs
        )
        count = shards.get(name, 1)
        for shard in range(count):
            _gtest(
                name = name if count == 1 else "{}_{}".format(name, shard),
                binary = ":{}_bin".format(name),
                deterministic = deterministic,
                env = {} if count == 1 else {"GTEST_SHARD_INDEX": str(shard), "GTEST_TOTAL_SHARDS": str(count)},
                labels = ["deterministic" if deterministic else "real_io"],
            )
