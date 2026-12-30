#!/usr/bin/env python3
"""Checks that no compile is reused after a change to which header an include finds.

A dep file lists the headers a compile read. Buck2 reuses the object while those stay the same, here
and through the remote cache, and does not notice a new header that would now be found instead.
buck2/cxx.bzl closes that by making the names of all headers part of the command.

usage: tools/check_dep_files.py    (needs a cache: see docs/build.md)
"""
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
OLD, NEW = '#define VALUE "old"\n', '#define VALUE "new"\n'
MAIN = '#include <cstdio>\n#include "{}"\nint main() {{ return std::puts(VALUE) < 0 ? 1 : 0; }}\n'

# Per case: the files before, and those written or removed (None) after. first/ comes before second/ in
# the include order, private/ belongs to the binary, and a header beside main.cpp to no rule.
CASES = {
    "earlier_directory": ({"main.cpp": MAIN.format("value.hpp"), "second/value.hpp": OLD}, {"first/value.hpp": NEW}),
    "beside_the_includer": (
        {"main.cpp": MAIN.format("outer/outer.hpp"), "first/outer/outer.hpp": '#include "inner/value.hpp"\n', "second/inner/value.hpp": OLD},
        {"first/outer/inner/value.hpp": NEW},
    ),
    "private_header": ({"main.cpp": MAIN.format("value.hpp"), "second/value.hpp": OLD}, {"private/value.hpp": NEW}),
    "beside_the_source": ({"main.cpp": MAIN.format("value.hpp"), "second/value.hpp": OLD}, {"value.hpp": NEW}),
    "has_include_appears": (
        {"main.cpp": MAIN.format("value.hpp"), "second/value.hpp": f'#if __has_include("extra.hpp")\n{NEW}#else\n{OLD}#endif\n'},
        {"first/extra.hpp": ""},
    ),
    "has_include_goes": (
        {"main.cpp": MAIN.format("value.hpp"), "second/value.hpp": f'#if __has_include("extra.hpp")\n{OLD}#else\n{NEW}#endif\n', "first/extra.hpp": ""},
        {"first/extra.hpp": None},
    ),
    "edited": ({"main.cpp": MAIN.format("value.hpp"), "second/value.hpp": OLD}, {"second/value.hpp": NEW}),
    # The one that should be reused, or the others prove nothing.
    "unused_edited": ({"main.cpp": MAIN.format("value.hpp"), "second/value.hpp": NEW, "first/unused.hpp": OLD}, {"first/unused.hpp": NEW}),
}
MAIN_BUCK = '''load("//buck2:cxx.bzl", "rme_cxx_binary")

rme_cxx_binary(
    name = "main",
    srcs = ["main.cpp"],
    headers = {path.removeprefix("private/"): path for path in glob(["private/**/*.hpp"])},
    header_namespace = "",
    deps = ["//shadow/{0}/first:lib", "//shadow/{0}/second:lib"],
)
'''
LIBRARY_BUCK = '''load("//buck2:cxx.bzl", "rme_cxx_library")

rme_cxx_library(
    name = "lib",
    exported_headers = glob(["**/*.hpp"]),
    header_namespace = "",
)
'''
# As buck2.data.ActionExecutionKind numbers them.
KINDS = {1: "compiled", 3: "action cache", 7: "local dep file", 9: "remote dep file"}
# So that a library's first header does not add its directory to the command.
ALWAYS = {
    "first/other.hpp": "",
    "second/other.hpp": "",
    "private/other.hpp": "",
    "first/BUCK": LIBRARY_BUCK,
    "second/BUCK": LIBRARY_BUCK,
}


def write(tree, files):
    for name, text in files.items():
        path = tree / name
        if text is None:
            path.unlink()
        else:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)


def buck2(tree, *args, env=None):
    run = subprocess.run(["tools/buck2", *args], cwd=tree, env={**os.environ, **(env or {})}, capture_output=True, text=True)
    if run.returncode != 0:
        sys.exit(run.stderr)
    return run.stdout


def values(tree, env):
    """What each case's program prints, and how its object was made."""
    shown = buck2(tree, "build", "--show-output", *(f"//shadow/{case}:main" for case in CASES), env=env)
    paths = {line.split(":")[0].rpartition("/")[2]: line.split()[1] for line in shown.splitlines() if "//shadow/" in line}
    printed = {case: subprocess.run([tree / path], capture_output=True, text=True).stdout.strip() for case, path in paths.items()}
    how = {}
    for line in buck2(tree, "log", "show").splitlines():
        if '"SpanEnd"' in line and '"ActionExecution"' in line and "main.cpp" in line:
            action = json.loads(line)["Event"]["data"]["SpanEnd"]["data"]["ActionExecution"]
            if action["name"]["category"] == "cxx_compile":
                case = json.dumps(action["key"]).split("//shadow/")[1].split('"')[0].split(":")[0]
                how[case] = KINDS.get(action["execution_kind"], action["execution_kind"])
    return printed, how


def check(remote):
    env = {"RME_SALT": f"shadow-{os.getpid()}", "RME_DEP_FILES": "on"} if remote else {"RME_CACHE": "off"}
    with tempfile.TemporaryDirectory() as temp:
        tree = pathlib.Path(temp).resolve()
        files = subprocess.run(["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard"], cwd=ROOT, check=True, capture_output=True, text=True).stdout
        for name in filter(None, files.split("\0")):
            if (ROOT / name).exists():
                (tree / name).parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(ROOT / name, tree / name)
        try:
            for case, (before, _) in CASES.items():
                write(tree / "shadow" / case, {"BUCK": MAIN_BUCK.replace("{0}", case), **ALWAYS, **before})
            values(tree, env)
            if remote:  # as a runner that has only the cache
                buck2(tree, "kill")
                shutil.rmtree(tree / "buck-out")
            for case, (_, after) in CASES.items():
                write(tree / "shadow" / case, after)
            printed, how = values(tree, env)
        finally:
            subprocess.run(["tools/buck2", "kill"], cwd=tree, capture_output=True)
    stale = [case for case in CASES if printed[case] != "new"]
    for case in CASES:
        print(f"{'remote' if remote else 'local ':7} {case:22} {'STALE' if case in stale else 'ok':6} {how.get(case, 'nothing ran')}")
    wanted = "remote dep file" if remote else "local dep file"
    if how.get("unused_edited") != wanted:
        sys.exit(f"an edit to an unused header did not come from the {wanted}, so this checked nothing")
    return stale


if __name__ == "__main__":
    if check(remote=False) + check(remote=True):
        sys.exit("a compile was reused although another header would be found now")
