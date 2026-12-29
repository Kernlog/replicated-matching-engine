#!/usr/bin/env python3
"""Runs simulator seeds on every core and names each one that fails.

  tools/sim_seeds.py pr                  # what CI runs for the commit checked out here
  tools/sim_seeds.py range 5000 12500    # 12,500 seeds from 5000 on, for the nightly

pr runs seeds that belong to this commit, so every commit explores new ones and a rerun repeats
them. If any fails it runs them on the parent too, which on a pull request is main without the
change. It also runs a fixed set twice, in separate processes, and compares every trace.

With --all-situations, range also fails if one in sim/situations.hpp never came up.
"""

import argparse
import collections
import concurrent.futures
import os
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
FIXED = range(1, 51)
FRESH_COUNT = 900
# Above every seed the nightly can reach, which numbers its blocks by date.
FRESH_FROM = 1 << 40
SECONDS_PER_SEED = 60
# A seed that never stops allocating should fail and be named, not take the machine down.
LIMITED = ["sh", "-c", 'ulimit -v 2000000 2>/dev/null; exec "$0" "$@"']


def git(*args):
    return subprocess.run(
        ["git", "-C", ROOT, *args], check=True, stdout=subprocess.PIPE, text=True
    ).stdout.strip()


def build(root):
    out = subprocess.run(
        [root / "tools/buck2", "build", "//tools:sim", "--show-full-simple-output"],
        check=True, stdout=subprocess.PIPE, text=True,
    )
    return out.stdout.strip()


def execute(binary, seeds, reached):
    """The output of each seed, or None if the process did not finish them all.

    Adds the seeds that reached each situation to reached.
    """
    try:
        done = subprocess.run(
            [*LIMITED, binary, "--seeds", f"{seeds[0]}..{seeds[-1]}"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            timeout=SECONDS_PER_SEED * len(seeds),
        )
    except subprocess.TimeoutExpired:
        return None, "  did not finish"
    blocks = {}
    counts = {}
    for line in done.stdout.splitlines():
        if line.startswith("reached="):
            situation, count = line.removeprefix("reached=").split(" seeds=")
            counts[situation] = int(count)
        elif line.startswith("seed="):
            seed = int(line.split()[0].removeprefix("seed="))
            blocks[seed] = [line]
        elif not line.startswith("seeds="):
            blocks[seed].append(line)
    if done.returncode not in (0, 1) or list(blocks) != list(seeds):
        return None, f"  exit code {done.returncode}\n{done.stderr.strip()}"
    reached.update(counts)
    return {seed: "\n".join(lines) for seed, lines in blocks.items()}, ""


def run_batch(binary, seeds):
    reached = collections.Counter()
    blocks, error = execute(binary, seeds, reached)
    if blocks is not None:
        return blocks, reached
    if len(seeds) == 1:
        return {seeds[0]: f"seed={seeds[0]} FAIL\n{error}"}, reached
    # A crash takes the rest of its batch with it, so each seed gets a process of its own.
    blocks = {}
    for seed in seeds:
        one, counts = run_batch(binary, [seed])
        blocks.update(one)
        reached.update(counts)
    return blocks, reached


def run(binary, seeds, batch=10, reached=None):
    parts = [seeds[at : at + batch] for at in range(0, len(seeds), batch)]
    results = {}
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        for blocks, counts in pool.map(lambda part: run_batch(binary, part), parts):
            results.update(blocks)
            if reached is not None:
                reached.update(counts)
    return results


def failures(results):
    return {seed: text for seed, text in results.items() if text.split("\n")[0].endswith(" FAIL")}


def replay(seed):
    return f"tools/buck2 run //tools:sim -- --seeds {seed} --verbose"


def fresh_seeds():
    # Actions checks a pull request out as a merge, whose second parent is the commit pushed.
    parents = git("rev-parse", "HEAD^@").split()
    commit = parents[1] if len(parents) > 1 else git("rev-parse", "HEAD")
    first = FRESH_FROM + int(commit[:8], 16) * FRESH_COUNT
    return commit, range(first, first + FRESH_COUNT)


def explain(failed, seeds):
    """Says of each failing seed whether the parent commit fails on it as well."""
    base = git("rev-parse", "--short", "HEAD^1")
    with tempfile.TemporaryDirectory() as temp:
        root = pathlib.Path(temp, "base")
        git("worktree", "add", "--detach", str(root), "HEAD^1")
        try:
            binary = build(root)
            on_base = failures({**run(binary, seeds), **run(binary, sorted(failed), 1)})
        except subprocess.CalledProcessError:
            return [f"Could not build the base, {base}, so this may or may not be a new bug."]
        finally:
            subprocess.run([root / "tools/buck2", "kill"], check=False, stderr=subprocess.DEVNULL)
            git("worktree", "remove", "--force", str(root))
    lines = []
    for seed in failed:
        if seed in on_base:
            lines.append(f"Seed {seed}: OLD BUG. The base, {base}, fails on it too.")
        else:
            lines.append(f"Seed {seed}: NEW FAILURE. The base, {base}, passes it.")
    lines.append(f"The base fails {len(on_base)} of the same {len(seeds)} fresh seeds.")
    if on_base and set(failed) - set(on_base):
        lines.append("So a new failure may be an old bug that this change moved to another seed.")
    return lines


def pull_request(args):
    binary = args.sim or build(ROOT)
    commit, seeds = fresh_seeds()
    print(f"fixed seeds {FIXED[0]}..{FIXED[-1]}, twice; fresh seeds {seeds[0]}..{seeds[-1]} from {commit[:8]}")
    first = run(binary, FIXED)
    # One process per seed, so state leaking from one seed into the next shows up as well.
    second = run(binary, FIXED, 1)
    fresh = run(binary, seeds)
    failed = failures({**first, **fresh})
    lines = [
        f"Seed {seed}: DIFFERENT TRACES from the same seed.\n{first[seed]}\n{second[seed]}"
        for seed in FIXED
        if first[seed] != second[seed]
    ]
    print(f"seeds={len(first) + len(fresh)} failed={len(failed)} differing={len(lines)}")
    if failed:
        for seed, text in failed.items():
            print(f"\n{text}\n  replay: {replay(seed)}")
        print(flush=True)
        lines += explain(failed, seeds)
    for line in lines:
        print(line)
    if lines and (summary := os.environ.get("GITHUB_STEP_SUMMARY")):
        with open(summary, "a", encoding="utf-8") as file:
            file.write("\n\n".join([*lines, *(f"`{replay(seed)}`" for seed in failed)]) + "\n")
    return 1 if lines else 0


def nightly(args):
    reached = collections.Counter()
    seeds = range(args.first, args.first + args.count)
    failed = failures(run(args.sim or build(ROOT), seeds, reached=reached))
    print(f"seeds={args.count} failed={len(failed)}")
    for seed, text in failed.items():
        print(f"{text}\n  replay: {replay(seed)}")
    never = [situation for situation, count in reached.items() if count == 0]
    for situation, count in sorted(reached.items(), key=lambda item: item[1]):
        print(f"reached {situation} in {count} seeds" if count else f"NEVER REACHED {situation}")
    return 1 if failed or (never and args.all_situations) else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    parser.add_argument("--sim", help="a simulator binary; built from this checkout if not given")
    commands = parser.add_subparsers(required=True)
    commands.add_parser("pr").set_defaults(function=pull_request)
    command = commands.add_parser("range")
    command.add_argument("first", type=int)
    command.add_argument("count", type=int)
    command.add_argument("--all-situations", action="store_true")
    command.set_defaults(function=nightly)
    args = parser.parse_args()
    return args.function(args)


if __name__ == "__main__":
    sys.exit(main())
