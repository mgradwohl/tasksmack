#!/usr/bin/env python3
"""Tests for tools/pidstat-threads.awk, measure-idle.sh's reader of pidstat's averages.

sysstat 12.7.7 prints the column names once, at the top, and not again on the "Average:" block, where the
script looked for them: every run ended in "Could not read pidstat's Average block" after its whole sample.
Canned pidstat output through the awk program, run by bash's awk; nothing is launched.
"""

import os
import shutil
import subprocess
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
AWK_PROGRAM = REPO_ROOT / "tools" / "pidstat-threads.awk"
BASH = os.environ.get("TASKSMACK_TEST_BASH") or shutil.which("bash") or "bash"

BANNER = "Linux 7.0.0-48-generic (host) \t12/13/26 \t_x86_64_\t(8 CPU)\n\n"
COLUMNS = "      UID      TGID       TID    %usr %system  %guest   %wait    %CPU   CPU  Command\n"
SAMPLE = (
    "16:56:42     1000      3681         -   50.00   25.00    0.00    0.00   75.00     2  TaskSmack\n"
    "16:56:42     1000         -      3681   50.00   25.00    0.00    0.00   75.00     2  |__TaskSmack\n\n"
)
AVERAGES = (
    "Average:     1000      3681         -    1.00    0.50    0.00    0.25    1.49     -  TaskSmack\n"
    "Average:     1000         -      3681    0.75    0.25    0.00    0.25    0.99     -  |__TaskSmack\n"
    "Average:     1000         -      3709    0.25    0.25    0.00    0.00    0.50     -  |__ts-log-flush\n"
)
ROWS = ["TOTAL 1.49", "THREAD 3681 TaskSmack 0.99", "THREAD 3709 ts-log-flush 0.50"]


class PidstatThreadsAwkTest(unittest.TestCase):
    def read(self, text):
        """The awk program's output lines for this pidstat output."""
        result = subprocess.run(
            [BASH, "-c", 'awk -f "$1"', "bash", AWK_PROGRAM.as_posix()],
            input=text,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout.splitlines()

    def test_a_header_only_at_the_top_is_enough(self):
        self.assertEqual(self.read(BANNER + "16:56:41" + COLUMNS + SAMPLE + AVERAGES), ROWS)

    def test_a_header_repeated_on_the_averages_reads_the_same(self):
        text = BANNER + "16:56:41" + COLUMNS + SAMPLE + "Average:" + COLUMNS + AVERAGES
        self.assertEqual(self.read(text), ROWS)

    def test_columns_are_found_by_name(self):
        # An older sysstat without %wait.
        text = (
            "16:56:41      UID      TGID       TID    %usr %system  %guest    %CPU   CPU  Command\n"
            "Average:     1000      3681         -    1.00    0.50    0.00    1.49     -  TaskSmack\n"
        )
        self.assertEqual(self.read(text), ["TOTAL 1.49"])

    def test_no_averages_give_no_rows(self):
        # measure-idle.sh reports this as an error: pidstat was cut short, or the process ended.
        self.assertEqual(self.read(BANNER + "16:56:41" + COLUMNS + SAMPLE), [])


if __name__ == "__main__":
    unittest.main()
