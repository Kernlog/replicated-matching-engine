#!/usr/bin/env python3
"""Runs a local cluster under open-loop load and says what each thread spent on a command.

usage: measure.py BIN RATE [--seconds 8] [--out FILE] [--preload LIB] [--probe DIR] [--perf cpu|calls|sched]
BIN holds rme_node and loadgen. Prints one JSON line; see README at the top of the notes."""
import argparse
import json
import os
import pathlib
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

WARMUP = 2.0
CALLS = ",".join("syscalls:sys_enter_" + name for name in """futex sendmsg sendto recvfrom recvmsg epoll_wait epoll_ctl
timerfd_settime ioctl read write pwritev fdatasync fsync clock_nanosleep sched_yield mprotect madvise munmap mmap""".split())


def read(path):
    try:
        return pathlib.Path(path).read_text()
    except OSError:
        return ""


def threads(pid):
    out = {}
    for task in pathlib.Path(f"/proc/{pid}/task").glob("*"):
        stat = read(task / "schedstat").split()
        if stat:
            switches = [int(n) for n in re.findall(r"ctxt_switches:\s+(\d+)", read(task / "status"))]
            out[int(task.name)] = (read(task / "comm").strip(), int(stat[0]), int(stat[1]), *switches)
    return out


def sockets():
    """bytes sent and received so far by (local port, remote port)"""
    text = subprocess.run(["ss", "-tinHO"], capture_output=True, text=True).stdout
    out = {}
    for line in text.splitlines():
        ends = re.search(r"127\.0\.0\.1\]?:(\d+)\s+\S*127\.0\.0\.1\]?:(\d+)", line)
        if ends:
            get = lambda key: int((re.search(rf"\b{key}:(\d+)", line) or [0, 0])[1])
            out[int(ends[1]), int(ends[2])] = (get("bytes_sent"), get("bytes_received"), get("segs_out"))
    return out


def allocations(directory, pid):
    out = {}
    try:
        raw = (pathlib.Path(directory) / f"{pid}.alloc").read_bytes()
    except OSError:
        return out
    for at in range(0, len(raw), 32):
        tid, calls, size, frees = (int.from_bytes(raw[at + i:at + i + 8], "little") for i in (0, 8, 16, 24))
        if tid:
            out[tid] = (calls, size, frees)
    return out


def wchar(pid):
    return int(re.search(r"wchar: (\d+)", read(f"/proc/{pid}/io"))[1])


def cpu():
    return [int(n) for n in read("/proc/stat").split("\n")[0].split()[1:9]]


def sample(nodes, load, counts):
    return {"t": time.monotonic(), "threads": {p: threads(p) for p in [*nodes, load]}, "ss": sockets(),
            "alloc": {p: allocations(counts, p) for p in nodes}, "wchar": {p: wchar(p) for p in nodes}, "cpu": cpu()}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("bin", type=pathlib.Path)
    parser.add_argument("rate", type=int)
    parser.add_argument("--seconds", type=float, default=8)
    parser.add_argument("--nodes", type=int, default=3)
    parser.add_argument("--connections", type=int, default=4)
    parser.add_argument("--loads", type=int, default=1, help="load generators to split the rate over")
    parser.add_argument("--flags", default="", help="more flags for every node")
    parser.add_argument("--data-root", default="/dev/shm")
    parser.add_argument("--pins", default="", help="--cpus of each node, as 0,1,1;2,3,3")
    parser.add_argument("--node-cpus", default="", help="taskset of all nodes")
    parser.add_argument("--load-cpus", default="", help="taskset of the load generator")
    parser.add_argument("--preload")
    parser.add_argument("--probe", help="directory for the events of a build with probes.patch")
    parser.add_argument("--perf", choices=["cpu", "graph", "calls", "sched"])
    parser.add_argument("--perf-out", default="perf")
    parser.add_argument("--label", default="")
    args = parser.parse_args()

    home = pathlib.Path(tempfile.mkdtemp(dir=args.data_root))
    base = 12000 + random.randrange(18000)
    members = [w for i in range(1, args.nodes + 1) for w in ("--member", f"127.0.0.1:{base + i}")]
    env = dict(os.environ, COUNT_DIR=str(home))
    if args.preload:
        env |= {"LD_PRELOAD": str(pathlib.Path(args.preload).resolve()), "NAME_THREADS": "1"}
    if args.probe:
        shutil.rmtree(args.probe, ignore_errors=True)
        pathlib.Path(args.probe).mkdir(parents=True)
        env["RME_PROBE"] = args.probe
    nodes = []
    loads = []
    perf = None
    try:
        for i in range(1, args.nodes + 1):
            log = open(home / f"node{i}.log", "w")
            pin = ["--cpus", *args.pins.split(";")[i - 1].split(",")] if args.pins else []
            nodes.append(subprocess.Popen(
                [*(["taskset", "-c", args.node_cpus] if args.node_cpus else []), args.bin / "rme_node", "--id", str(i), "--data-dir", home / str(i), "--listen", "127.0.0.1",
                 "--client-port", str(base + 10 + i), *members, *pin, *args.flags.split()], env=env, stdout=log, stderr=log))
        time.sleep(2)
        gateways = [w for i in range(1, args.nodes + 1) for w in ("--member", f"127.0.0.1:{base + 10 + i}")]
        command = [*(["taskset", "-c", args.load_cpus] if args.load_cpus else []), args.bin / "loadgen", *gateways, "--rate", str(args.rate // args.loads), "--seconds", str(args.seconds),
                                 "--warmup", str(WARMUP), "--connections", str(args.connections)]
        for _ in range(args.loads):
            loads.append(subprocess.Popen(command,
                                env={k: v for k, v in env.items() if k != "LD_PRELOAD"},
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True))
            time.sleep(0.3)
        load = loads[0]
        time.sleep(WARMUP + 0.5)
        pids = [n.pid for n in nodes]
        first = sample(pids, load.pid, home)
        ports = [remote for (local, remote) in first["ss"] if base + 10 < remote <= base + 10 + args.nodes]
        leader = max(set(ports), key=ports.count) - base - 10 if ports else 1
        follower = 1 if leader != 1 else 2
        if args.perf:
            who = ",".join(str(pids[i - 1]) for i in ((leader, follower) if args.nodes > 1 else (leader,)))
            span = str(min(4, args.seconds - 1.5))
            out = args.perf_out
            command = {
                "cpu": ["perf", "record", "-q", "-e", "cpu-clock", "-F", "1999", "-p", who, "-o", out, "--", "sleep", span],
                "graph": ["perf", "record", "-q", "-e", "cpu-clock", "-F", "299", "--call-graph", "dwarf,8192", "-p", who, "-o", out, "--", "sleep", span],
                "calls": ["perf", "stat", "--per-thread", "-x", ",", "-e", CALLS, "-o", out, "-p", who, "--", "sleep", span],
                "sched": ["perf", "record", "-q", "-e", "sched:sched_switch,sched:sched_wakeup", "-a", "-k", "CLOCK_MONOTONIC", "-m", "4096", "-o", out, "--", "sleep", str(args.seconds - 1)],
            }[args.perf]
            perf = subprocess.run(["sudo", *command], capture_output=True, text=True)
            if perf.returncode != 0:
                print(perf.stderr[-2000:], file=sys.stderr)
        else:
            time.sleep(max(0.5, args.seconds - 1))
        second = sample(pids, load.pid, home)
        text, errors = load.communicate(timeout=args.seconds + 40)
        for other in loads[1:]:
            more = other.communicate(timeout=60)
            errors += more[1]
            text += " " + re.sub(r"(\w[\w.]*)=", r"other_\1=", more[0])
        dropped = sum(read(home / f"node{i}.log").count("leader") for i in range(1, args.nodes + 1))
        report(args, first, second, pids, load.pid, leader, follower, base, text, errors, dropped)
    finally:
        for load in loads:
            if load.poll() is None:
                load.kill()
        for node in nodes:
            node.send_signal(signal.SIGTERM)
        for node in nodes:
            try:
                node.wait(10)
            except subprocess.TimeoutExpired:
                node.kill()
        shutil.rmtree(home, ignore_errors=True)


def report(args, a, b, pids, load, leader, follower, base, text, errors, elections):
    span = b["t"] - a["t"]
    result = {k: float(v) for k, v in re.findall(r"(\S+?)=([\d.]+)", text)}
    out = {"label": args.label or args.bin.name, "offered": args.rate, "nodes": args.nodes, "result": result,
           "errors": errors.strip()[-300:], "leader": leader, "leader_pid": pids[leader - 1],
           "follower_pid": pids[follower - 1] if args.nodes > 1 else 0, "span_s": round(span, 2), "role_lines": elections}

    def moved(match, field):
        return sum(v[field] - a["ss"].get(k, (0, 0, 0))[field] for k, v in b["ss"].items() if match(*k))

    client = base + 10 + leader
    commands = moved(lambda l, r: l == client, 1) / 64
    commands = max(commands, 1)
    out["commands_s"] = round(commands / span)
    total = [y - x for x, y in zip(a["cpu"], b["cpu"])]
    out["machine_busy"] = round(1 - (total[3] + total[4]) / sum(total), 3)
    rows = {}
    shown = [("leader", pids[leader - 1]), ("loadgen", load)]
    if args.nodes > 1:
        shown.append(("follower", pids[follower - 1]))
    for who, pid in shown:
        for tid, now in sorted(b["threads"][pid].items()):
            was = a["threads"][pid].get(tid)
            if not was:
                continue
            run, wait = (now[1] - was[1]) / 1e9 / span, (now[2] - was[2]) / 1e9 / span
            if run < 0.002:
                continue
            name = now[0] if who != "loadgen" else ("sender" if tid == pid else "reader")
            row = rows.setdefault(f"{who}/{name}", {"cpu": 0, "waits_for_cpu": 0, "switches_per_cmd": 0})
            row["cpu"] += run
            row["waits_for_cpu"] += wait
            row["switches_per_cmd"] += sum(now[3:]) / commands - sum(was[3:]) / commands
            row["us_per_cmd"] = row["cpu"] * span * 1e6 / commands
            x, y = (s["alloc"].get(pid, {}).get(tid) for s in (a, b))
            if x and y:
                row["allocs_per_cmd"] = (y[0] - x[0]) / commands
                row["alloc_bytes_per_cmd"] = (y[1] - x[1]) / commands
    out["threads"] = {k: {n: round(v, 3) for n, v in row.items()} for k, row in rows.items()}
    peers = range(base + 1, base + 1 + args.nodes)
    out["bytes_per_cmd"] = {
        "client_in": round(moved(lambda l, r: l == client, 1) / commands, 1),
        "client_out": round(moved(lambda l, r: l == client, 0) / commands, 1),
        "peers_all_nodes": round(moved(lambda l, r: l in peers or r in peers, 0) / commands, 1),
        "peer_segments_all_nodes": round(moved(lambda l, r: l in peers or r in peers, 2) / commands, 2),
        "client_segments_out": round(moved(lambda l, r: l == client, 2) / commands, 2),
        "disk_leader": round((b["wchar"][pids[leader - 1]] - a["wchar"][pids[leader - 1]]) / commands, 1),
        "disk_all_nodes": round(sum(b["wchar"][p] - a["wchar"][p] for p in pids) / commands, 1),
    }
    print(json.dumps(out), flush=True)


main()
