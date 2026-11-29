import unittest

import cshogi


class UsiMoveTest(unittest.TestCase):
    def test_drop_requires_exactly_four_characters(self):
        board = cshogi.Board("4k4/9/9/9/9/9/9/9/4K4 b R 1")
        move = board.move_from_usi("R*5b")
        self.assertIn(move, board.legal_moves)
        self.assertEqual(cshogi.move_to_usi(move), "R*5b")
        for text in ("R*5b+", "R*5bBAD", "R*5b\0", "R*5", "R*", "R"):
            with self.subTest(text=text):
                self.assertEqual(board.move_from_usi(text), 0)
