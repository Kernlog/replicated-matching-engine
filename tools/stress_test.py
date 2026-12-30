"""python3 -m unittest discover -s tools -p '*_test.py'"""

import argparse
import contextlib
import io
import json
import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).parent))
import stress


class UpperBound(unittest.TestCase):
    def test_is_three_over_n_without_failures_and_grows_with_them(self):
        self.assertAlmostEqual(stress.upper_bound(0, 300), 3 / 300, delta=1e-4)
        # Clopper-Pearson, one sided: 1 of 10 and 5 of 10.
        self.assertAlmostEqual(stress.upper_bound(1, 10), 0.3942, delta=1e-4)
        self.assertAlmostEqual(stress.upper_bound(5, 10), 0.7776, delta=1e-4)
        self.assertEqual(stress.upper_bound(4, 4), 1.0)


class Runs(unittest.TestCase):
    def test_every_test_runs_once_even_when_time_is_up(self):
        with tempfile.TemporaryDirectory() as temp:
            out = pathlib.Path(temp)
            (out / "cases.json").write_text(json.dumps({"A.a": ["true"], "B.b": ["true"], "C.c": ["false"]}))
            stress.run_all(argparse.Namespace(out=out, condition="disk", mode="release", minutes=0, seed=1, jobs=1, runs=9))
            tests = json.loads((out / "disk-1.result.json").read_text())["tests"]
            self.assertEqual({name: test["runs"] for name, test in tests.items()}, {"A.a": 1, "B.b": 1, "C.c": 1})
            self.assertEqual(tests["C.c"]["failures"], 1)

    def test_the_report_names_what_never_ran_and_fails(self):
        with tempfile.TemporaryDirectory() as temp:
            tests = {"A.a": {"runs": 4, "failures": 0, "seconds": 1.0}, "B.b": {"runs": 0, "failures": 0, "seconds": 0.0}}
            pathlib.Path(temp, "x.result.json").write_text(json.dumps({"condition": "disk", "tests": tests}))
            printed = io.StringIO()
            with contextlib.redirect_stdout(printed):
                self.assertEqual(stress.report(argparse.Namespace(dir=pathlib.Path(temp))), 1)
            self.assertIn("1 never ran: B.b (disk)", printed.getvalue())


if __name__ == "__main__":
    unittest.main()
