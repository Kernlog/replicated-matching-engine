"""python3 -m unittest discover -s tools -p '*_test.py'"""

import argparse
import collections
import contextlib
import io
import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).parent))
import sim_seeds

# Seed 7 breaks an invariant, seed 13 kills the process, every process prints its own trace of 20.
# Seed 40 allocates more than any seed may.
FAKE_SIM = f"""#!{sys.executable}
import os, sys
first, last = map(int, sys.argv[2].split(".."))
for seed in range(first, last + 1):
    if seed == 13:
        sys.stdout.flush()
        os.abort()
    if seed == 40:
        bytearray(4 << 30)
    trace = os.getpid() if seed == 20 else seed
    print(f"seed={{seed}} trace={{trace}}", "FAIL" if seed == 7 else "ok")
    if seed == 7:
        print("  two leaders")
print(f"seeds={{last - first + 1}} failed={{int(first <= 7 <= last)}}")
print(f"reached=two_leaders seeds={{int(first <= 7 <= last)}}")
sys.exit(first <= 7 <= last)
"""


class SimSeeds(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.sim = pathlib.Path(temp.name, "sim")
        self.sim.write_text(FAKE_SIM)
        self.sim.chmod(0o755)

    def test_names_failing_and_crashing_seeds_and_keeps_the_rest(self):
        reached = collections.Counter()
        results = sim_seeds.run(self.sim, range(1, 31), reached=reached)
        self.assertEqual(list(results), list(range(1, 31)))
        failed = sim_seeds.failures(results)
        self.assertEqual(list(failed), [7, 13])
        self.assertIn("two leaders", failed[7])
        self.assertIn("exit code -6", failed[13])
        self.assertEqual(reached["two_leaders"], 1)

    def test_a_second_run_differs_only_where_the_simulator_does(self):
        first = sim_seeds.run(self.sim, range(14, 31))
        second = sim_seeds.run(self.sim, range(14, 31), 1)
        self.assertEqual([seed for seed in first if first[seed] != second[seed]], [20])

    @unittest.skipUnless(sys.platform == "linux", "macOS has no such limit")
    def test_a_seed_that_eats_all_memory_is_named(self):
        self.assertEqual(list(sim_seeds.failures(sim_seeds.run(self.sim, range(38, 43)))), [40])

    def test_the_nightly_fails_when_a_situation_never_came_up(self):
        def nightly(first, count):
            args = argparse.Namespace(sim=self.sim, first=first, count=count, all_situations=True)
            with contextlib.redirect_stdout(io.StringIO()) as out:
                return sim_seeds.nightly(args), out.getvalue()

        status, output = nightly(1, 5)
        self.assertEqual(status, 1)
        self.assertIn("NEVER REACHED two_leaders", output)
        self.assertNotIn("NEVER", nightly(1, 10)[1])


if __name__ == "__main__":
    unittest.main()
