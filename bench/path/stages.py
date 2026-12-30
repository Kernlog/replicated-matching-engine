#!/usr/bin/env python3
"""Where the time of a command went, from the events a build with probes.patch left in a directory.

usage: stages.py DIR [--sched PERF_SCRIPT_TEXT] [--skip SECONDS]"""
import argparse
import pathlib
import sys

import numpy as np

KINDS = """intended sent client_ack gateway propose refuse ready taken release applied reply_out step_append step_ack
commit queued written net_read recv_append recv_ack sync_start synced ack_pop gap sleep image image_end erased compact_end
roll roll_end drop_segment drop_segment_end ack_write busy""".split()
K = {name: i + 1 for i, name in enumerate(KINDS)}
EVENT = np.dtype([("t", "<i8"), ("a", "<u8"), ("b", "<u8"), ("kind", "<u4"), ("who", "<u4")])


def load(directory):
    """events by process, in time order, each with the thread that made it"""
    processes = {}
    for path in sorted(pathlib.Path(directory).glob("*.bin")):
        pid, tid = map(int, path.stem.split("-"))
        events = np.fromfile(path, EVENT)
        used = int(np.argmin(events["t"] != 0)) if (events["t"] == 0).any() else len(events)
        if used == len(events):
            print(f"{path.name}: full, later events are missing", file=sys.stderr)
        processes.setdefault(pid, []).append((tid, events[:used].copy()))
    return processes


class Process:
    def __init__(self, parts):
        self.parts = parts
        self.tid = {}

    def of(self, name, who=None):
        found = []
        for tid, events in self.parts:
            hit = events[events["kind"] == K[name]]
            if who is not None:
                hit = hit[hit["who"] == who]
            if len(hit):
                self.tid[name] = tid
                found.append(hit)
        if not found:
            return np.empty(0, EVENT)
        out = np.concatenate(found)
        return out[np.argsort(out["t"], kind="stable")]


def reached(events, index, field="a"):
    """when a counter that only grows first reached each index; -1 if it never did"""
    if not len(events):
        return np.full(len(index), -1, np.int64)
    high = np.maximum.accumulate(events[field])
    at = np.searchsorted(high, index)
    times = np.append(events["t"], -1)
    return times[at]


def quantiles(x):
    return [float(np.mean(x)) / 1e3] + [float(np.percentile(x, q)) / 1e3 for q in (50, 90, 99, 99.9)]


STAGES = [
    ("client late", "intended", "sent", "client"),
    ("client write to gateway decoded", "sent", "gateway", "L.gateway"),
    ("gateway to core (ring, wait for core)", "gateway", "propose", "L.core"),
    ("propose to Ready, handed to disk and network", "propose", "ready", "L.core"),
    ("core to network thread, encoded", "ready", "queued", "L.network"),
    ("written, wire, follower network thread, decoded", "queued", "f_recv", "F.network"),
    ("follower network to core", "f_recv", "f_step", "F.core"),
    ("follower core, handed to disk", "f_step", "f_ready", "F.core"),
    ("follower storage thread, durable", "f_ready", "f_synced", "F.storage"),
    ("follower core lets the ack go", "f_synced", "f_reply", "F.core"),
    ("ack: network thread, wire, decoded", "f_reply", "l_recv", "L.network"),
    ("leader network to core", "l_recv", "l_step", "L.core"),
    ("wait for the leader's own disk", "l_step", "commit", "L.core"),
    ("commit to Ready", "commit", "taken", "L.core"),
    ("held for later writes to be durable", "taken", "release", "L.storage"),
    ("applied, gateway woken, takes the ack", "release", "ack_pop", "L.gateway"),
    ("gateway write, wire, client has it", "ack_pop", "client_ack", "client"),
]


def chain(processes, skip):
    nodes = {pid: Process(parts) for pid, parts in processes.items()}
    client = next(p for p in nodes.values() if len(p.of("intended")))
    leader = next(p for p in nodes.values() if len(p.of("gateway")))
    followers = [p for p in nodes.values() if p is not client and p is not leader]
    acks = client.of("client_ack")
    intended, sent = client.of("intended"), client.of("sent")
    key = lambda e: e["who"].astype(np.uint64) << np.uint64(40) | e["a"]
    # An ack of the session that opened the connection has no send of its own here.
    keys = key(acks)
    order = np.argsort(keys, kind="stable")
    keys, acks = keys[order], acks[order]

    def by_command(events):
        k = key(events)
        o = np.argsort(k, kind="stable")
        k, t = k[o], events["t"][o]
        at = np.minimum(np.searchsorted(k, keys), len(k) - 1)
        return np.where(k[at] == keys, t[at], -1)

    T = {"client_ack": acks["t"], "intended": by_command(intended), "sent": by_command(sent),
         "gateway": by_command(leader.of("gateway")), "propose": by_command(leader.of("propose")),
         "ack_pop": by_command(leader.of("ack_pop"))}
    index = acks["b"]
    T["ready"] = reached(leader.of("ready"), index, "b")
    for name in ("taken", "release", "applied"):
        T[name] = reached(leader.of(name), index, "b")
    T["commit"] = reached(leader.of("commit"), index)
    T["l_synced"] = reached(leader.of("synced"), index)
    # The follower whose ack the leader handled first.
    peers = sorted(set(leader.of("step_ack")["who"].tolist()))
    paths = []
    for peer in peers:
        acked = leader.of("recv_ack", peer)
        best = next(f for f in followers if len(f.of("step_append", peer)))
        paths.append({"queued": reached(leader.of("queued", peer), index), "f_recv": reached(best.of("recv_append"), index),
                      "f_step": reached(best.of("step_append"), index), "f_ready": reached(best.of("ready"), index, "b"),
                      "f_synced": reached(best.of("synced"), index), "f_reply": reached(best.of("reply_out"), index),
                      "l_recv": reached(acked, index), "l_step": reached(leader.of("step_ack", peer), index), "node": best})
    which = np.zeros(len(index), np.int64)
    if len(paths) == 2:
        first = [np.where(p["l_step"] < 0, np.iinfo(np.int64).max, p["l_step"]) for p in paths]
        which = (first[1] < first[0]).astype(np.int64)
    for name in ("queued", "f_recv", "f_step", "f_ready", "f_synced", "f_reply", "l_recv", "l_step"):
        T[name] = np.choose(which, [p[name] for p in paths]) if paths else T["ready"]
    good = T["intended"] >= T["intended"][T["intended"] > 0].min() + int(skip * 1e9)
    for name, times in T.items():
        good &= times > 0
    print(f"{len(index)} acks, {int(good.sum())} followed through every stage after {skip} s")
    return {n: t[good] for n, t in T.items()}, which[good], index[good], leader, paths, client


def table(T):
    total = T["client_ack"] - T["intended"]
    print(f"{'stage':50} {'mean':>8} {'p50':>8} {'p90':>8} {'p99':>8} {'p99.9':>9}  share of mean")
    for title, start, end, _ in STAGES:
        d = T[end] - T[start]
        m = quantiles(d)
        print(f"{title:50} " + " ".join(f"{v:8.1f}" for v in m) + f"  {100 * np.mean(d) / np.mean(total):5.1f}%")
    print(f"{'total, us':50} " + " ".join(f"{v:8.1f}" for v in quantiles(total)))
    own = T["l_synced"] - T["ready"]
    print(f"{'(leader Ready to its own disk)':50} " + " ".join(f"{v:8.1f}" for v in quantiles(own)))


def intervals(process, begin, end):
    a, b = process.of(begin)["t"], process.of(end)["t"]
    at = np.searchsorted(b, a)
    ok = at < len(b)
    return np.stack([a[ok], b[at[ok]]], 1) if len(a) else np.empty((0, 2), np.int64)


def counts(T, leader, paths, index):
    span = (T["intended"].max() - T["intended"].min()) / 1e9
    commands = len(index)
    print(f"\ncommands per entry {commands / len(np.unique(index)):.2f}, commands/s followed {commands / span:.0f}")
    low, high = T["intended"].min(), T["client_ack"].max()
    for name, node in [("leader", leader)] + [(f"follower {i + 1}", p["node"]) for i, p in enumerate(paths)]:
        inside = lambda k: (lambda e: e[(e["t"] >= low) & (e["t"] <= high)])(node.of(k))
        per = lambda k: len(inside(k)) / commands
        works = inside("sync_start")["a"]
        gaps = inside("gap")["a"]
        print(f"{name}: per command: Readies with entries {per('ready'):.3f}, frames queued {per('queued'):.3f}, "
              f"peer writes {per('written'):.3f}, peer reads {per('net_read'):.3f}, group commits {per('sync_start'):.3f} "
              f"(works each {works.mean() if len(works) else 0:.2f}), client writes {per('ack_write'):.3f}; "
              f"refusals {len(inside('refuse'))}, sleeps {len(inside('sleep'))}, "
              f"core loops over 50 us {len(gaps)}, over 1 ms {int((gaps > 1e6).sum())}, longest {gaps.max() / 1e3 if len(gaps) else 0:.0f} us")
        busy = inside("busy")
        if len(busy) > 1:
            print(f"    core busy {100 * (busy['a'][-1] - busy['a'][0]) / (busy['t'][-1] - busy['t'][0]):.0f}% of the time")
        for title, begin, end in (("snapshot image", "image", "image_end"), ("cut the log", "image_end", "erased"),
                                  ("copy the image, hand it over", "erased", "compact_end"), ("segment change", "roll", "roll_end"),
                                  ("segment removal", "drop_segment", "drop_segment_end")):
            i = intervals(node, begin, end)
            i = i[(i[:, 0] >= low) & (i[:, 1] <= high)]
            if len(i):
                d = (i[:, 1] - i[:, 0]) / 1e3
                print(f"    {title}: {len(d)} times, median {np.median(d):.0f} us, longest {d.max():.0f} us")


def costs(T, leader, paths):
    """each command's latency against what overlapped it, whatever its longest stage was"""
    total = T["client_ack"] - T["intended"]
    limit = np.percentile(total, 99.9)
    for name, node in [("leader", leader)] + [(f"follower {i + 1}", p["node"]) for i, p in enumerate(paths)]:
        for what, begin, end in (("compaction", "image", "compact_end"), ("segment change", "roll", "roll_end")):
            for t0, t1 in intervals(node, begin, end):
                hit = (T["client_ack"] > t0) & (T["intended"] < t1)
                if hit.any():
                    print(f"  {name} {what} of {(t1 - t0) / 1e3:.0f} us: {int(hit.sum())} commands met it, slowest "
                          f"{total[hit].max() / 1e3:.0f} us, {int((total[hit] >= limit).sum())} of the {int((total >= limit).sum())} over p99.9")


def tail(T, which, leader, paths, sched, quantile=99.9):
    total = T["client_ack"] - T["intended"]
    limit = np.percentile(total, quantile)
    slow = np.flatnonzero(total >= limit)
    print(f"\np{quantile}: {len(slow)} commands over {limit / 1e3:.0f} us; what their longest stage was, and what went on in it")
    d = np.stack([T[end][slow] - T[start][slow] for _, start, end, _ in STAGES])
    worst = d.argmax(0)
    windows = {}
    for name, node in [("leader", leader)] + [(f"follower {i}", p["node"]) for i, p in enumerate(paths)]:
        windows[name] = {"compaction": intervals(node, "image", "compact_end"), "segment change": intervals(node, "roll", "roll_end"),
                         "segment removal": intervals(node, "drop_segment", "drop_segment_end")}
    tally = {}
    shares = {}
    for column, i in enumerate(slow):
        title, start, end, thread = STAGES[worst[column]]
        t0, t1 = T["intended"][i], T["client_ack"][i]
        cause = []
        for name in ("leader", f"follower {which[i]}"):
            for what, spans in windows.get(name, {}).items():
                if len(spans):
                    overlap = np.clip(np.minimum(spans[:, 1], t1) - np.maximum(spans[:, 0], t0), 0, None).sum()
                    if overlap > 0.25 * (t1 - t0):
                        cause.append(f"{name.split()[0]} {what}")
        label = " + ".join(cause)
        if not label and sched is not None:
            tid = thread_of(thread, leader, paths, which[i])
            if tid:
                run, wait, idle = sched.state(tid, T[start][i], T[end][i])
                label = max(((run, "running"), (wait, "ready but not on a CPU"), (idle, "asleep")))[1]
                label = f"{thread} {label}"
        label = label or "no event of ours"
        tally[title, label] = tally.get((title, label), 0) + 1
        shares[label] = shares.get(label, 0) + 1
    for (title, label), n in sorted(tally.items(), key=lambda x: -x[1])[:14]:
        print(f"  {100 * n / len(slow):5.1f}%  {title}: {label}")
    print("  by cause: " + ", ".join(f"{k} {100 * n / len(slow):.0f}%" for k, n in sorted(shares.items(), key=lambda x: -x[1])))
    # Neighbours in time are one incident.
    begins = np.sort(T["intended"][slow])
    print(f"  {1 + int((np.diff(begins) > 5e6).sum())} incidents (more than 5 ms apart)")


def thread_of(name, leader, paths, which):
    side, _, role = name.partition(".")
    event = {"network": "queued", "core": "ready", "storage": "synced", "gateway": "gateway"}.get(role)
    if event is None:
        return None
    node = leader if side == "L" else paths[which]["node"]
    if event not in node.tid:
        node.of(event)
    return node.tid.get(event)


class Sched:
    """perf script of sched_switch and sched_wakeup, with times in CLOCK_MONOTONIC"""

    def __init__(self, path):
        import re
        switch = re.compile(r"\s(\d+\.\d+):\s+sched:sched_switch:\s.*?:(\d+) \[\d+\] (\S+) ==> .*:(\d+) \[\d+\]")
        wake = re.compile(r"\s(\d+\.\d+):\s+sched:sched_wakeup:\s.*:(\d+) \[\d+\]")
        self.lines = {}
        for line in open(path, errors="replace"):
            if found := switch.search(line):
                t = int(float(found[1]) * 1e9)
                self.lines.setdefault(int(found[2]), []).append((t, 1 if found[3].startswith("R") else 2))
                self.lines.setdefault(int(found[4]), []).append((t, 0))
            elif found := wake.search(line):
                self.lines.setdefault(int(found[2]), []).append((int(float(found[1]) * 1e9), 3))
        self.lines = {tid: np.array(sorted(x), np.int64) for tid, x in self.lines.items()}

    def state(self, tid, t0, t1):
        """ns running, waiting for a CPU, asleep"""
        x = self.lines.get(tid)
        out = [0, 0, 0]
        if x is None:
            return 0, 0, int(t1 - t0)
        at = max(np.searchsorted(x[:, 0], t0) - 1, 0)
        state, since = 0, t0
        while at < len(x) and x[at, 0] < t1:
            t, what = max(int(x[at, 0]), int(t0)), int(x[at, 1])
            out[state] += max(0, t - since)
            since = t
            # A wakeup of a thread that is still running changes nothing.
            state = {0: 0, 1: 1, 2: 2, 3: 1 if state == 2 else state}[what]
            at += 1
        out[state] += max(0, int(t1) - since)
        return tuple(int(v) for v in out)


def waiting(T, which, leader, paths, sched, sample=4000):
    """of each stage, how long the thread that has to act was ready but had no CPU"""
    rng = np.random.default_rng(1)
    chosen = rng.choice(len(which), min(sample, len(which)), replace=False)
    print("\nof each stage, while the thread it waits for was: running / ready but not on a CPU / asleep (mean us)")
    sums = np.zeros(3)
    for title, start, end, thread in STAGES:
        states = [sched.state(tid, T[start][i], T[end][i]) for i in chosen
                  if (tid := thread_of(thread, leader, paths, which[i]))]
        if states:
            m = np.mean(states, 0) / 1e3
            sums += m
            print(f"{title:50} " + " ".join(f"{v:8.1f}" for v in m))
    print(f"{'all':50} " + " ".join(f"{v:8.1f}" for v in sums))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("directory")
    parser.add_argument("--sched")
    parser.add_argument("--skip", type=float, default=2.5)
    args = parser.parse_args()
    T, which, index, leader, paths, _ = chain(load(args.directory), args.skip)
    table(T)
    counts(T, leader, paths, index)
    costs(T, leader, paths)
    sched = Sched(args.sched) if args.sched else None
    if sched and sched.lines:
        low, high = min(x[0, 0] for x in sched.lines.values()), max(x[-1, 0] for x in sched.lines.values())
        inside = (T["intended"] > low) & (T["client_ack"] < high)
        T, which = {k: v[inside] for k, v in T.items()}, which[inside]
        waiting(T, which, leader, paths, sched)
    tail(T, which, leader, paths, sched)
    tail(T, which, leader, paths, sched, 99)


main()
