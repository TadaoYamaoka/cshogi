import subprocess
import sys
import unittest

from cshogi import CSA


class CsaPositionTests(unittest.TestCase):
    def test_individual_pieces_and_hand(self):
        record, = CSA.Parser.parse_str("P+99OU23KI00HI\nP-11OU21KY\n+")
        self.assertEqual(record.sfen, "7lk/9/7G1/9/9/9/9/9/K8 b R 1")

    def test_rank_with_trailing_comment(self):
        rank = "P1-KY-KE-GI-KI-OU-KI-GI-KE-KY"
        record, = CSA.Parser.parse_str(rank + ",'comment\n+")
        self.assertEqual(record.sfen, "lnsgkgsnl/9/9/9/9/9/9/9/9 b - 1")
        with self.assertRaises(ValueError):
            CSA.Parser.parse_str(rank[:-3] + ",'comment\n+")

    def test_rank_and_individual_placements_in_either_order(self):
        rank = "P1-KY" + " * " * 8
        for placement, overlap in (("P+91KI", True), ("P+81KI", False)):
            for lines in ((rank, placement), (placement, rank)):
                with self.subTest(lines=lines):
                    text = "\n".join((*lines, "+"))
                    if overlap:
                        with self.assertRaisesRegex(ValueError, "Square already occupied"):
                            CSA.Parser.parse_str(text)
                    else:
                        record, = CSA.Parser.parse_str(text)
                        self.assertEqual(record.sfen, "lG7/9/9/9/9/9/9/9/9 b - 1")

    def test_invalid_positions_raise_without_terminating_process(self):
        invalid = (
            "P+01FU", "P-10FU", "P+a1FU", "P+23K", "P+23XX",
            "P+00OU", "P-00TO", "P+23KI23FU", "PI82H", "PI82XX",
            "P1-KY", "P1" + " * " * 8 + "-XX",
        )
        result = subprocess.run(
            [sys.executable, "-c",
             "import sys\n"
             "from cshogi import CSA\n"
             "for record in sys.argv[1:]:\n"
             "    try:\n"
             "        CSA.Parser.parse_str(record)\n"
             "    except ValueError:\n"
             "        continue\n"
             "    raise AssertionError(record)\n",
             *(line + "\n+" for line in invalid), "P+99OU"],
            capture_output=True, text=True, timeout=15,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
