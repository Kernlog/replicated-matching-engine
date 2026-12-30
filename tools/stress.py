#!/usr/bin/env python3
"""Runs every real_io test many times and measures how often each one fails.

  tools/stress.py run --condition disk --minutes 10 --out /tmp/stress   # normal, cpu or disk
  tools/stress.py run --only Client. --runs 300 --out /tmp/stress
  tools/stress.py report /tmp/stress                                    # merges every result below

cpu gives all the tests together one core; disk gives them a file system of their own with few
writes per second. Both use cgroup limits, so they need systemd and sudo but starve nothing else.
"""

import argparse
import collections
import concurrent.futures
import json
import os
import pathlib
import random
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
TIMEOUT = 600
# A test that has used this share of the time sits out, so slow tests cannot crowd out the rest.
MAX_SHARE = 0.1
CPU_QUOTA = "100%"
WRITE_IOPS = 200


def build(mode):
    def buck2(*args):
        out = subprocess.run([ROOT / "tools/buck2", *args], check=True, stdout=subprocess.PIPE)
        return json.loads(out.stdout)

    flags = ["--target-platforms", f"//buck2:{mode}"]
    query = "attrfilter(labels, real_io, //tests/...)"
    tests = [name.split(" (")[0] for name in buck2("cquery", *flags, "--json", query)]
    node = "root//node:rme_node"
    built = buck2("build", *flags, "--show-full-json-output", *tests, node)

    cases = {}
    for test in sorted(tests):
        if test not in built:
            # Script tests build nothing. Each is a script of the same name that takes the node.
            package, name = test.removeprefix("root//").split(":")
            script = ROOT / package / f"{name}.sh"
            if not script.exists():
                raise SystemExit(f"{test} built nothing and {script} does not exist")
            cases[name] = [str(script), built[node]]
            continue
        listing = subprocess.run(
            [built[test], "--gtest_list_tests"], check=True, capture_output=True, text=True
        ).stdout
        suite = ""
        for line in listing.splitlines():
            if line.startswith("  "):
                case = suite + line.split()[0]
                cases[case] = [built[test], f"--gtest_filter={case}"]
            elif line.endswith("."):
                suite = line
    return cases


def run_once(command):
    start = time.monotonic()
    try:
        done = subprocess.run(
            command, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=TIMEOUT
        )
        output, failed = done.stdout, done.returncode != 0
        output += f"\nexit code {done.returncode}\n".encode()
    except subprocess.TimeoutExpired as hung:
        output, failed = (hung.stdout or b"") + f"\nkilled after {TIMEOUT} s\n".encode(), True
    return failed, time.monotonic() - start, output


def run_all(args):
    cases = json.loads((args.out / "cases.json").read_text())
    results = {case: {"runs": 0, "failures": 0, "seconds": 0.0} for case in cases}
    label = args.condition if args.mode == "release" else f"{args.condition}-{args.mode}"
    started = time.monotonic()
    deadline = started + args.minutes * 60
    order = random.Random(args.seed)

    # The first round ends late rather than leave a test out.
    def job(case):
        if done and time.monotonic() > deadline:
            return None
        return run_once(cases[case])

    # Copies of a test start together, so each runs in parallel with itself, in an order that
    # changes every round.
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        done = 0
        while done < args.runs and (done == 0 or time.monotonic() < deadline):
            copies = min(args.jobs, args.runs - done)
            share = MAX_SHARE * args.jobs * (time.monotonic() - started)
            due = [case for case in sorted(cases) if results[case]["seconds"] <= share]
            due = due or sorted(cases)
            names = [name for name in order.sample(due, len(due)) for _ in range(copies)]
            for case, result in zip(names, pool.map(job, names)):
                if result is None:
                    continue
                failed, seconds, output = result
                entry = results[case]
                entry["runs"] += 1
                entry["seconds"] += seconds
                if failed:
                    if entry["failures"] == 0:
                        name = f"{label}-{case.replace('/', '_')}-{args.seed}.log"
                        (args.out / name).write_bytes(output)
                    entry["failures"] += 1
            done += copies
    (args.out / f"{label}-{args.seed}.result.json").write_text(
        json.dumps({"condition": label, "tests": results}, indent=1)
    )


def run(args):
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=True)
    cases = {k: v for k, v in build(args.mode).items() if args.only in k}
    if not cases:
        sys.exit(f"no real_io test matches {args.only!r}")
    (args.out / "cases.json").write_text(json.dumps(cases))
    inner = [sys.executable, __file__, "inner", *sys.argv[2:]]
    if args.condition == "normal":
        subprocess.run(inner, check=True)
        return
    scope = ["sudo", "systemd-run", "--scope", "--quiet", f"--uid={os.getuid()}"]
    if args.condition == "cpu":
        subprocess.run([*scope, "-p", f"CPUQuota={CPU_QUOTA}", *inner], check=True)
        return
    # A file system of its own: throttled writes would otherwise hold up the journal, and with it
    # every fsync, of the disk everything else uses.
    with tempfile.TemporaryDirectory() as temp:
        image, mount = pathlib.Path(temp, "image"), pathlib.Path(temp, "mount")
        mount.mkdir()
        with image.open("wb") as file:
            file.truncate(8 << 30)
        subprocess.run(["mkfs.ext4", "-q", image], check=True)
        subprocess.run(["sudo", "mount", "-o", "loop", image, mount], check=True)
        try:
            subprocess.run(["sudo", "chmod", "1777", mount], check=True)
            device = subprocess.run(
                ["findmnt", "-no", "SOURCE", mount], check=True, capture_output=True, text=True
            ).stdout.strip()
            limit = f"IOWriteIOPSMax={device} {WRITE_IOPS}"
            env = {**os.environ, "TMPDIR": str(mount)}
            subprocess.run([*scope, "-p", limit, "-E", f"TMPDIR={mount}", *inner], check=True, env=env)
        finally:
            subprocess.run(["sudo", "umount", mount], check=True)


def upper_bound(failures, runs):
    """The failure rate that would show this few failures only 5% of the time; 3/n for none."""

    def at_most(rate):
        total = term = (1 - rate) ** runs
        for k in range(failures):
            term *= (runs - k) / (k + 1) * rate / (1 - rate)
            total += term
        return total

    if failures == runs:
        return 1.0
    low, high = 0.0, 1.0 - 1e-9
    for _ in range(50):
        middle = (low + high) / 2
        low, high = (middle, high) if at_most(middle) > 0.05 else (low, middle)
    return high


def report(args):
    totals = collections.defaultdict(lambda: [0, 0, 0.0])
    for path in args.dir.rglob("*.result.json"):
        result = json.loads(path.read_text())
        for case, entry in result["tests"].items():
            total = totals[result["condition"], case]
            total[0] += entry["runs"]
            total[1] += entry["failures"]
            total[2] += entry["seconds"]
    if not totals:
        sys.exit(f"no results below {args.dir}")
    failed = sum(failures > 0 for _, failures, _ in totals.values())
    missed = [f"{case} ({condition})" for (condition, case), (runs, _, _) in sorted(totals.items()) if runs == 0]
    print(f"{failed} of {len(totals)} test and condition pairs failed at least once.\n")
    if missed:
        print(f"{len(missed)} never ran: {', '.join(missed)}\n")
    print("| condition | test | runs | failures | rate | 95% upper bound | mean s |")
    print("|---|---|--:|--:|--:|--:|--:|")
    for (condition, case), (runs, failures, seconds) in sorted(
        totals.items(), key=lambda item: (-item[1][1] / max(item[1][0], 1), item[0])
    ):
        if runs == 0:
            continue
        bound = upper_bound(failures, runs)
        print(
            f"| {condition} | {case} | {runs} | {failures} | {failures / runs:.2%} "
            f"| {bound:.2%} | {seconds / runs:.2f} |"
        )
    return 1 if failed or missed else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("run", "inner"):
        command = commands.add_parser(name)
        command.add_argument("--condition", choices=["normal", "cpu", "disk"], default="normal")
        command.add_argument("--mode", choices=["release", "asan", "tsan"], default="release")
        command.add_argument("--runs", type=int, default=1_000_000)
        command.add_argument("--minutes", type=float, default=10)
        command.add_argument("--jobs", type=int, default=4)
        command.add_argument("--only", default="", help="tests whose name contains this")
        command.add_argument("--seed", type=int, default=0, help="orders the tests, names the result")
        command.add_argument("--out", type=pathlib.Path, required=True)
    commands.add_parser("report").add_argument("dir", type=pathlib.Path)
    args = parser.parse_args()
    return {"run": run, "inner": run_all, "report": report}[args.command](args)


if __name__ == "__main__":
    sys.exit(main())
