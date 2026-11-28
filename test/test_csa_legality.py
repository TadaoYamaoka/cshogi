import unittest

import cshogi
from cshogi import CSA


def square(coords):
    file, rank = map(int, coords)
    return (file - 1) * 9 + rank - 1


def candidate_move(board, csa):
    dest = square(csa[2:4])
    if csa.startswith("00"):
        pieces = {"FU": cshogi.PAWN, "KY": cshogi.LANCE, "KE": cshogi.KNIGHT,
                  "OU": cshogi.KING, "TO": cshogi.PROM_PAWN}
        return board.drop_move(dest, pieces[csa[4:]])
    return board.move(square(csa[:2]), dest, csa[4:] in ("NY", "TO", "NK", "NG"))


class CsaLegalityTest(unittest.TestCase):
    def test_conversion_and_push(self):
        board = cshogi.Board()
        for valid in ("7776FU", "3334FU"):
            before = board.sfen(), board.history
            for text in ("", "+7776FU", "7776TO", "７７７６FU", "7776XX", "0090FU"):
                self.assertEqual(board.move_from_csa(text), 0)
                self.assertEqual(board.push_csa(text), 0)
            move = board.move_from_csa(valid)
            self.assertIn(move, board.legal_moves)
            self.assertTrue(board.is_legal(move))
            self.assertEqual((board.sfen(), board.history), before)
            self.assertEqual(board.push_csa(valid), move)
            self.assertEqual(board.history, before[1] + [move])

    def test_rules_for_both_sides(self):
        # Rotate the position and both move coordinates to exercise White as well.
        cases = [
            ("k8/9/9/9/9/9/9/9/K8 b PLN 1", (),
             ("0011FU", "0011KY", "0011KE", "0012KE", "0055OU", "0055TO")),
            ("k8/6NPL/5N3/9/9/9/9/9/K8 b - 1", ("1211NY", "2221TO", "4331NK"),
             ("1211KY", "2221FU", "4331KE")),
            ("k8/9/9/4N4/9/9/9/9/K8 b - 1", ("5442NK",), ("5442KE",)),
            ("k8/9/4S4/4P4/9/9/9/9/K8 b P 1", ("5344GI", "5344NG"), ("0056FU",)),
            ("4k4/9/3LGL3/9/9/9/9/9/4K4 b P 1", (), ("0052FU",)),
            ("k3r4/9/9/9/9/9/9/4G4/4K4 b - 1", (), ("5848KI",)),
            ("k3r4/9/9/9/9/9/9/5G3/4K4 b - 1", (), ("4847KI",)),
        ]
        for sfen, valid, invalid in cases:
            for rotated in (False, True):
                board = cshogi.Board(cshogi.rotate_sfen(sfen) if rotated else sfen)
                legal = set(board.legal_moves)
                for text in (*valid, *invalid):
                    csa = text.translate(str.maketrans("123456789", "987654321")) if rotated else text
                    with self.subTest(sfen=board.sfen(), csa=csa):
                        move = board.move_from_csa(csa)
                        self.assertEqual(bool(move), text in valid)
                        if move:
                            self.assertIn(move, legal)
                        candidate = candidate_move(board, csa)
                        self.assertEqual(board.is_legal(candidate), text in valid)
                        self.assertEqual(candidate in legal, text in valid)

    def test_integer_encoding(self):
        board = cshogi.Board()
        quiet = board.push_csa("7776FU")
        board.push_csa("3334FU")
        capture = board.move_from_csa("8822UM")
        self.assertIn(capture, board.legal_moves)
        self.assertFalse(board.is_legal(capture & ~(15 << 20)))
        board.push(capture)
        board.push_csa("3122GI")
        drop = board.move_from_csa("0055KA")
        self.assertIn(drop, board.legal_moves)
        for bad in (drop | (1 << 16), drop | (1 << 14), drop | (1 << 20)):
            self.assertFalse(board.is_legal(bad))
        board.reset()
        for bad in (0, -1, quiet | (1 << 20), quiet | (1 << 15), quiet | (1 << 24),
                    quiet | (1 << 14), quiet | 127, 127 << 7):
            self.assertFalse(board.is_legal(bad))
        for bad in (1 << 31, -(1 << 31) - 1):
            with self.assertRaises(OverflowError):
                board.is_legal(bad)

    def test_pseudo_legal_keeps_existing_behavior(self):
        board = cshogi.Board()
        move = board.move_from_csa("7776FU")
        for candidate in (move | (1 << 14), move | (1 << 20)):
            self.assertTrue(board.is_pseudo_legal(candidate))
            self.assertFalse(board.is_legal(candidate))

    def test_round_trip(self):
        board = cshogi.Board()
        for next_move in ("7776FU", "3334FU", "8822UM", "3122GI", "0055KA"):
            for move in board.legal_moves:
                self.assertEqual(board.move_from_csa(cshogi.move_to_csa(move)), move)
                self.assertTrue(board.is_legal(move))
            self.assertTrue(board.push_csa(next_move))

    def test_parser_reports_line_before_appending(self):
        with self.assertRaisesRegex(ValueError, "Invalid line 3: \\+7776TO"):
            CSA.Parser.parse_str("PI\n+\n+7776TO")
        parser = CSA.Parser()
        with self.assertRaisesRegex(ValueError, "Invalid line 4: -3334TO"):
            parser.parse_csa_str("PI\n+\n+7776FU\n-3334TO")
        self.assertEqual(parser.moves, [cshogi.Board().move_from_csa("7776FU")])

    def test_parser_uses_game_relative_line_numbers(self):
        for line in ("+7776TO", "?"):
            with self.subTest(line=line):
                with self.assertRaises(ValueError) as error:
                    CSA.Parser.parse_str("PI\n+\n+7776FU\n%TORYO\n/\nPI\n+\n" + line)
                self.assertEqual(str(error.exception), f"Invalid line 3: {line}")
