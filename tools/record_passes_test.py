import json
import unittest

import record_passes


def run(name, command, status):
    report = {"details": {"command_kind": {"command": command}}, "status": {status: {}}}
    end = {"data": {"TestRun": {"suite": {"suite_name": name}, "command_report": report}}}
    return json.dumps({"Event": {"data": {"SpanEnd": end}}})


class RecordPassesTest(unittest.TestCase):
    def test_takes_only_passes_that_ran_here(self):
        here = {"LocalCommand": {"action_digest": "abc:147"}}
        events = [
            run("passed", here, "Success"),
            run("failed", here, "Failure"),
            run("cached", {"RemoteCommand": {"action_digest": "def:147"}}, "Success"),
            json.dumps({"Event": {"data": {"SpanStart": {"data": {"TestRun": {}}}}}}),
        ]
        self.assertEqual(list(record_passes.passes(events)), [("passed", "abc")])

    def test_result_is_a_protobuf_field_with_the_output(self):
        self.assertEqual(record_passes.action_result(b"ok\n"), b"\x2a\x03ok\n")


if __name__ == "__main__":
    unittest.main()
