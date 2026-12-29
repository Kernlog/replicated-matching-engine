#!/usr/bin/env python3
"""Summarize Buck2 builds as markdown: where the time went and what bounds it.

usage: build_report.py HEAD_DIR [BASE_DIR]

Each DIR holds what tools/build_profile.sh recorded: <build>.events.jsonl (buck2 log show) and
<build>.graph.jsonl (buck2 log graph) for each build it ran.
"""
import collections
import json
import pathlib
import sys

MARKER = "<!-- rme-build -->"
LOCAL, CACHED = 1, 3
# One run on a shared machine: a smaller change says nothing.
NOISE_PERCENT, NOISE_SECONDS = 15.0, 2.0
BUILDS = {
    "cold": "Clean build, empty cache",
    "warm": "Clean build, full cache",
    "noop": "Nothing changed",
    "header": "Code change in `core/strong.hpp`",
}


class Build:
    def __init__(self, events, graph):
        self.wall = 0.0
        self.actions = []
        self.by_span = {}
        for line in events.read_text().splitlines():
            span = json.loads(line).get("Event", {})
            end = span.get("data", {}).get("SpanEnd")
            if not end:
                continue
            kind, data = next(iter(end["data"].items()))
            if kind == "Command":
                self.wall = end["duration_us"] / 1e6
            elif kind == "ActionExecution" and data["execution_kind"] in (LOCAL, CACHED):
                self.actions.append(self.action(data))
                self.by_span[span["span_id"]] = self.actions[-1]
        self.graph = [json.loads(line) for line in graph.read_text().splitlines()]

    @staticmethod
    def action(data):
        label = next(iter(data["key"]["owner"].values()))["label"]
        # For a cache hit this is what the action cost whoever ran it first.
        cost = sum(c["details"]["metadata"]["execution_time_us"] or 0 for c in data["commands"])
        return {
            "target": f"{label['package'].removeprefix('root')}:{label['name']}",
            "category": data["name"]["category"],
            "file": data["name"]["identifier"].removesuffix(" (pic)"),
            "cached": data["execution_kind"] == CACHED,
            "seconds": cost / 1e6,
        }

    def ran(self):
        return [a for a in self.actions if not a["cached"]]

    def work(self):
        return sum(a["seconds"] for a in self.ran())

    def avoided(self):
        return sum(a["seconds"] for a in self.actions if a["cached"])

    def critical_path(self):
        """The costliest chain of dependent actions, by time spent running and not queueing.

        Buck2's own critical path counts the wait for a free core, so on a busy machine it blames
        whichever action happened to start last.
        """
        nodes = {}
        for record in self.graph:
            if record["kind"] == "action":
                nodes[record["span"]] = record["deps"], record["tsets"], record["reused"]
            elif record["kind"] == "tset":
                nodes["tset", record["id"]] = record["own"], record["children"], record["reused"]
            elif record["kind"] == "alias" and record["canonical_span"]:
                nodes["reused", record["id"]] = [record["canonical_span"]], [], []

        def inputs(node):
            spans, tsets, reused = nodes.get(node, ([], [], []))
            return [*spans, *(("tset", t) for t in tsets), *(("reused", r) for r in reused)]

        best = {}
        for root in nodes:
            stack = [root]
            while stack:
                node = stack[-1]
                pending = [] if node in best else [n for n in inputs(node) if n not in best]
                if pending:
                    stack.extend(pending)
                    continue
                stack.pop()
                cost, chain = max((best[n] for n in inputs(node)), key=lambda b: b[0], default=(0, []))
                action = self.by_span.get(node)
                if action:
                    cost, chain = cost + action["seconds"], [*chain, action]
                best[node] = cost, chain
        return max(best.values(), key=lambda b: b[0], default=(0, []))


def load(directory):
    root = pathlib.Path(directory)
    return {
        name: Build(root / f"{name}.events.jsonl", root / f"{name}.graph.jsonl")
        for name in BUILDS
        if (root / f"{name}.events.jsonl").exists()
    }


def change(base, head):
    if not base:
        return "-"
    percent = (head - base) / base * 100
    if abs(percent) < NOISE_PERCENT or abs(head - base) < NOISE_SECONDS:
        return "about the same"
    return f"{percent:+.0f}% " + ("faster" if percent < 0 else "**slower**")


def work_avoided(build):
    total = build.avoided() + build.work()
    return f"{build.avoided() / total:.0%} ({build.avoided():.0f} of {total:.0f} s)" if total else "-"


def overview(head, base):
    versus = "Base | Head | Change" if base else "Head"
    yield f"| Build | {versus} | Actions run | From cache | Work avoided |"
    yield "|---|" + "---|" * (3 if base else 1) + "---|---|---|"
    for name, title in BUILDS.items():
        if name not in head:
            continue
        build = head[name]
        cells = [f"{build.wall:.1f} s"]
        if base:
            old = base[name].wall if name in base else None
            cells = [f"{old:.1f} s" if old is not None else "-", *cells, change(old, build.wall)]
        yield (f"| {title} | " + " | ".join(cells)
               + f" | {len(build.ran())} | {len(build.actions) - len(build.ran())} | {work_avoided(build)} |")


def critical_path(chain):
    yield "```mermaid"
    yield "gantt"
    yield "  title Longest chain of dependent actions (seconds)"
    yield "  dateFormat x"
    yield "  axisFormat %S.%L"
    start = 0
    for action in chain:
        end = start + max(1, round(action["seconds"] * 1000))
        what = f"{action['target']} {action['file'] or action['category']}"
        yield f"  {what.removeprefix('//').replace(':', ' ')} :{start}, {end}"
        start = end
    yield "```"


def by_category(build):
    totals = collections.defaultdict(lambda: [0, 0.0])
    for action in build.ran():
        totals[action["category"]][0] += 1
        totals[action["category"]][1] += action["seconds"]
    yield "| Kind of action | Count | Total time |"
    yield "|---|---|---|"
    for category, (count, seconds) in sorted(totals.items(), key=lambda item: -item[1][1])[:6]:
        yield f"| `{category}` | {count} | {seconds:.1f} s |"


def slowest(head, base):
    before = {(a["target"], a["category"], a["file"]): a["seconds"]
              for a in (base["cold"].ran() if "cold" in base else [])}
    yield "| Slowest actions |" + (" Base |" if base else "") + " Head |"
    yield "|---|" + ("---|" if base else "") + "---|"
    for action in sorted(head["cold"].ran(), key=lambda a: -a["seconds"])[:10]:
        old = before.get((action["target"], action["category"], action["file"]))
        row = f"| `{action['target']}` {action['file'] or action['category']} |"
        if base:
            row += f" {old:.1f} s |" if old is not None else " - |"
        yield f"{row} {action['seconds']:.1f} s |"


def report(head, base):
    if "cold" not in head or not head["cold"].ran():
        sys.exit("no profile of a clean build to report")
    cold = head["cold"]
    longest, chain = cold.critical_path()
    yield MARKER
    yield "### Build time" + (" (base against head)" if base else "")
    yield ""
    yield from overview(head, base)
    yield ""
    yield ("Work avoided counts seconds instead of actions: what the cached actions cost whoever ran them"
           " first, out of that plus what ran here. When it is well below the share of actions from the"
           " cache, the few misses were the expensive ones.")
    yield ""
    yield (f"The clean build did {cold.work():.0f} s of work in {cold.wall:.0f} s. Its longest chain"
           f" of dependent actions took {longest:.0f} s: more cores or machines cannot get the build"
           f" much below that.")
    yield ""
    yield from critical_path(chain)
    yield ""
    yield "<details><summary>Where the time went</summary>"
    yield ""
    yield from by_category(cold)
    yield ""
    yield from slowest(head, base)
    yield ""
    yield "</details>"
    yield ""
    yield ("One run of each on a shared runner, so only large changes are called out, and each"
           " action's time includes sharing the machine with the others. The `build-profile` artifact"
           " holds a timeline of each build and a flame graph of the slowest compiles: open the"
           " `.trace.json*` files in https://ui.perfetto.dev.")


def main():
    head = load(sys.argv[1])
    base = load(sys.argv[2]) if len(sys.argv) > 2 else {}
    print("\n".join(report(head, base)))


if __name__ == "__main__":
    main()
