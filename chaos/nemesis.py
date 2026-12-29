#!/usr/bin/env python3
"""Fault injection against the compose cluster while chaos_client records a history.

usage: nemesis.py --faults kill,partition,latency,pause,wipe --seconds 60 --seed 1 --out run/

Each fault holds for 1-4 s, then heals, then the cluster gets 1-3 s of calm. Every fault and heal
is written to nemesis.tsv in the output directory with its time, so a failing history can be lined
up against what the cluster went through.
"""
import argparse
import pathlib
import random
import subprocess
import sys
import time

NODES = ["node1", "node2", "node3"]


def sh(*args):
    """Fails the run when a command does, so no fault is logged that did not happen."""
    done = subprocess.run(args, capture_output=True, text=True)
    if done.returncode != 0:
        sys.exit(f"{' '.join(args)}: {done.stderr.strip()}")
    return done.stdout.strip()


def container(node):
    return sh("docker", "compose", "ps", "-aq", node)


def beside(script, *flags):
    """Runs a script next to a node, so the node's own image needs neither tools nor privileges."""
    return sh("docker", "run", "--rm", *flags, "rme-chaos-tools:local", "sh", "-ec", script)


def network(node, script):
    beside(script, "--network", f"container:{container(node)}", "--cap-add", "NET_ADMIN")


def volume(node, script):
    return beside(script, "--volumes-from", container(node), "--network", "none", "--user", "10001")


def ip_of(node):
    return sh("docker", "inspect", "-f", "{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}",
              container(node))


class Nemesis:
    def __init__(self, rng, log, out):
        self.rng = rng
        self.log = log
        self.out = out
        self.wipes = 0
        self.start = time.monotonic()

    def note(self, what):
        self.log.write(f"{time.monotonic() - self.start:.3f}\t{what}\n")
        self.log.flush()
        print(what, flush=True)

    def kill(self):
        node = self.rng.choice(NODES)
        sh("docker", "kill", "-s", "KILL", container(node))
        self.note(f"kill {node}")
        return lambda: (sh("docker", "compose", "start", node), self.note(f"start {node}"))

    def partition(self):
        alone = self.rng.choice(NODES)
        rest = [n for n in NODES if n != alone]
        ips = {n: ip_of(n) for n in NODES}
        network(alone, "\n".join(f"iptables -A INPUT -s {ips[other]} -j DROP\n"
                                 f"iptables -A OUTPUT -d {ips[other]} -j DROP" for other in rest))
        self.note(f"partition {alone} | {' '.join(rest)}")

        def heal():
            network(alone, "iptables -F")
            self.note("heal partition")
        return heal

    def latency(self):
        node = self.rng.choice(NODES)
        delay = self.rng.choice([20, 50, 100])
        network(node, f"tc qdisc replace dev eth0 root netem delay {delay}ms {delay // 2}ms")
        self.note(f"latency {node} {delay}ms")

        def heal():
            network(node, "tc qdisc del dev eth0 root")
            self.note(f"heal latency {node}")
        return heal

    def wipe(self):
        # Two lost nodes out of three cannot elect anyone, so one recovers before the next goes.
        recovering = [n for n in NODES if volume(n, "ls /data/LOST_STATE 2>/dev/null || true")]
        if recovering:
            self.note(f"wipe skipped: {' '.join(recovering)} still recovering")
            return lambda: None
        node = self.rng.choice(NODES)
        sh("docker", "kill", "-s", "KILL", container(node))
        # With compaction on, this disk may hold the last record of some committed entries.
        self.wipes += 1
        sh("docker", "compose", "cp", f"{node}:/data", str(self.out / f"wiped-{self.wipes}-{node}"))
        volume(node, "rm -rf /data/* && touch /data/LOST_STATE")
        self.note(f"wipe {node}")
        return lambda: (sh("docker", "compose", "start", node), self.note(f"start {node}"))

    def pause(self):
        node = self.rng.choice(NODES)
        sh("docker", "pause", container(node))
        self.note(f"pause {node}")
        return lambda: (sh("docker", "unpause", container(node)),
                        self.note(f"unpause {node}"))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--faults", default="kill,partition,latency,pause")
    parser.add_argument("--seconds", type=float, default=60)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--out", type=pathlib.Path, default=pathlib.Path("run"))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    rng = random.Random(args.seed)
    with open(args.out / "nemesis.tsv", "w") as log:
        nemesis = Nemesis(rng, log, args.out)
        faults = [getattr(nemesis, name) for name in args.faults.split(",")]
        deadline = time.monotonic() + args.seconds
        while time.monotonic() < deadline:
            heal = rng.choice(faults)()
            time.sleep(rng.uniform(1, 4))
            heal()
            time.sleep(rng.uniform(1, 3))
    return 0


if __name__ == "__main__":
    sys.exit(main())
