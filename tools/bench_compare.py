#!/usr/bin/env python3
"""Render a markdown table comparing Google Benchmark JSON runs of a base and a head build.

usage: bench_compare.py BASE_SHA HEAD_SHA BASE_DIR HEAD_DIR

Each DIR holds benchmark JSON files and optionally sizes.json ({"name": bytes}). Benchmarks whose
binaries are the same on both sides are left out by the caller; both are empty if all are.
"""
import json
import pathlib
import statistics
import sys

MARKER = "<!-- rme-bench -->"
NOISE = 5.0
STANDARD = {
    "name", "family_index", "per_family_instance_index", "run_name", "run_type", "repetitions",
    "repetition_index", "threads", "iterations", "real_time", "cpu_time", "time_unit", "label",
    "error_occurred", "error_message", "aggregate_name", "aggregate_unit",
}
TO_NS = {"ns": 1, "us": 1e3, "ms": 1e6, "s": 1e9}


def metrics(directory):
    samples = {}
    for path in sorted(pathlib.Path(directory).glob("*.json")):
        if path.name == "sizes.json":
            continue
        for b in json.loads(path.read_text())["benchmarks"]:
            if b.get("run_type") != "iteration":
                continue
            name = b["run_name"].split("/")[0]
            values = {k: v for k, v in b.items() if k not in STANDARD and isinstance(v, (int, float))}
            if not values:
                values["time_ns"] = b["real_time"] * TO_NS[b["time_unit"]]
            for metric, value in values.items():
                samples.setdefault((name, metric), []).append(value)
    sizes = pathlib.Path(directory) / "sizes.json"
    if sizes.exists():
        for name, value in json.loads(sizes.read_text()).items():
            samples[("binary size", name)] = [value]
    return samples


def higher_is_better(metric):
    return metric.endswith("_per_second")


def fmt(metric, value):
    if metric == "items_per_second":
        return f"{value / 1e6:.2f}M/s"
    if metric == "bytes_per_second":
        return f"{value / 1e9:.2f} GB/s"
    if metric.endswith("_ns"):
        return f"{value:,.0f} ns"
    if metric.endswith("_mb"):
        return f"{value:,.1f} MB"
    if metric.endswith("bytes") or metric.startswith("replay"):
        return f"{value / 1024:,.1f} KiB"
    return f"{value:,.2f}"


def label(metric):
    return {"items_per_second": "throughput", "bytes_per_second": "throughput"}.get(metric, metric)


def change_cell(metric, bases, heads):
    base, head = statistics.median(bases), statistics.median(heads)
    if base == 0:
        return "+0.0%" if head == 0 else "new nonzero"
    change = (head - base) / base * 100
    # The same code run twice often moves 5%, but rarely past every run of the other side.
    overlap = min(bases) <= max(heads) and min(heads) <= max(bases)
    if abs(change) < NOISE or overlap:
        return f"{change:+.1f}%"
    better = change > 0 if higher_is_better(metric) else change < 0
    word = ("faster" if better else "**slower**") if metric.endswith(("_second", "_ns")) else (
        "better" if better else "**worse**")
    return f"{change:+.1f}% {word}"


def main():
    base_sha, head_sha, base_dir, head_dir = sys.argv[1:5]
    base, head = metrics(base_dir), metrics(head_dir)
    if not base and not head:
        print(f"{MARKER}\n### Benchmarks\n\nThe benchmark binaries of `{head_sha[:7]}` are those of"
              f" `{base_sha[:7]}`, byte for byte. There is nothing to measure.")
        return
    lines = [
        MARKER,
        f"### Benchmarks: base `{base_sha[:7]}` vs head `{head_sha[:7]}`",
        "",
        "| Benchmark | Metric | Base | Head | Change |",
        "|---|---|---|---|---|",
    ]

    def median(metric, values):
        return fmt(metric, statistics.median(values)) if values else "-"

    for name, metric in sorted(base.keys() | head.keys()):
        b, h = base.get((name, metric)), head.get((name, metric))
        change = change_cell(metric, b, h) if b and h else "new" if h else "removed"
        cells = [median(metric, b), median(metric, h), change]
        lines.append(f"| `{name}` | {label(metric)} | " + " | ".join(cells) + " |")
    lines += [
        "",
        "Benchmarks whose binary did not change are left out.",
        f"Medians of alternated base/head runs on pinned cores of a shared GitHub runner;"
        f" a change is named only past {NOISE:.0f}% and when no base run overlaps a head run. Latency includes one `steady_clock` read per"
        f" command. Raw JSON is attached to the run as the `bench-results` artifact.",
    ]
    print("\n".join(lines))


if __name__ == "__main__":
    main()
