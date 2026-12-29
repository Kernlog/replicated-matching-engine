"""python3 -m unittest discover -s tools -p '*_test.py'"""

import pathlib
import sys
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


if __name__ == "__main__":
    unittest.main()
