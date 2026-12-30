#!/usr/bin/env python3
"""Records the tests that the last `tools/buck2 test` ran and that passed in the build cache.

usage: tools/buck2 log show | tools/record_passes.py http://127.0.0.1:9093

Buck2 looks a test run up in the cache if its rule allows that, but never uploads one. Each entry goes
under the key Buck2 computed for the run, which covers the command, the environment it declares and
every file it declares, by content.
"""
import json
import sys
import urllib.request


def passes(events):
    for line in events:
        if '"TestRun"' not in line:
            continue
        run = json.loads(line)["Event"]["data"].get("SpanEnd", {}).get("data", {}).get("TestRun")
        # One that came from the cache has no local command.
        command = run and run["command_report"]["details"]["command_kind"]["command"].get("LocalCommand")
        if command and "Success" in run["command_report"]["status"]:
            yield run["suite"]["suite_name"], command["action_digest"].partition(":")[0]


def action_result(output):
    """An ActionResult of the Remote Execution API with exit code 0 and this as its stdout."""
    assert len(output) < 128
    return bytes([5 << 3 | 2, len(output)]) + output


if __name__ == "__main__":
    recorded = 0
    for name, digest in passes(sys.stdin):
        body = action_result(b"passed on main, not run again\n")
        urllib.request.urlopen(urllib.request.Request(f"{sys.argv[1]}/ac/{digest}", data=body, method="PUT"))
        recorded += 1
        print(digest[:16], name)
    if recorded == 0:
        sys.exit("tools/record_passes.py: the last command ran no test that passed")
