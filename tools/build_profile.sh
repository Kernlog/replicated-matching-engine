#!/usr/bin/env bash
# Builds everything with an empty cache, a full one, unchanged and after a header edit, and records each
# build's event log, critical path and timeline, plus -ftime-trace flame graphs of the slowest
# compiles. tools/build_report.py turns the result into a table.
# usage: tools/build_profile.sh OUT_DIR [TARGET...]    (needs a cache: see docs/build.md)
set -euo pipefail
out=$(mkdir -p "$1" && cd "$1" && pwd)
shift
cd "$(dirname "$0")/.."
targets=("${@:-//...}")

record() {
  tools/buck2 log show > "$out/$1.events.jsonl"
  tools/buck2 log graph > "$out/$1.graph.jsonl" 2>/dev/null
  tools/buck2 log chrome-trace --trace-path "$out/$1.trace.json.gz" >/dev/null 2>&1
}
logged() {
  local log=$out/$1.log
  shift
  "$@" > "$log" 2>&1 || { tail -40 "$log"; exit 1; }
}
build() {
  logged "$1" tools/buck2 build --setting event_log.action_graph=true "${targets[@]}"
  record "$1"
}

# Third-party downloads are inputs of a clean build, not work it does. clean drops them.
clean() {
  tools/buck2 clean >/dev/null 2>&1
  logged fetch tools/buck2 build $(sed -n 's/^    name = "\(.*\.src\)",$/\/\/third_party:\1/p' third_party/BUCK)
}

# A fresh salt means nothing in the cache matches, so the first build fills it for the second.
RME_SALT=$(date +%s)-$$
export RME_SALT
clean
build cold
python3 -B - "$out" <<'EOF'
import json, pathlib, subprocess, sys

sys.path.insert(0, "tools")
from build_report import Build

out = pathlib.Path(sys.argv[1])
build = Build(out / "cold.events.jsonl", out / "cold.graph.jsonl")
cost = {(a["target"], a["file"]): a["seconds"] for a in build.ran() if a["category"] == "cxx_compile"}
ran = subprocess.run(["tools/buck2", "log", "what-ran", "--format", "json"], capture_output=True, text=True, check=True)
commands = {}
for line in ran.stdout.splitlines():
    entry = json.loads(line)
    target, _, action = entry["identity"].partition(" ")
    if "(cxx_compile " in action and entry["reproducer"]["executor"] == "Local":
        source = action.split("(cxx_compile ")[1].split(" ")[0].removesuffix(")")
        commands[target.removeprefix("root"), source] = entry["reproducer"]["details"]["command"]
for key in sorted(commands, key=lambda k: -cost.get(k, 0))[:5]:
    command, source = commands[key], key[1].replace("/", "_")
    # Drop the wrapper Buck2 puts in front of the compiler and compile to a scratch object.
    command = command[next(i for i, word in enumerate(command) if "clang++" in word):]
    command[command.index("-o") + 1] = str(out / "scratch.o")
    subprocess.run([*command, f"-ftime-trace={out / source}.compile.trace.json"], check=True)
(out / "scratch.o").unlink(missing_ok=True)
EOF

clean
build warm
build noop
header=core/strong.hpp
cp "$header" "$out/header.orig"
trap 'cp "$out/header.orig" "$header"; rm "$out/header.orig"' EXIT
# Emitted by everything that includes it, so objects change and links rerun, as for a real edit.
echo "__attribute__((used)) inline int profile_probe_$(date +%s) = 0;" >> "$header"
build header
