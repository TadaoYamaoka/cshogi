import unittest
from itertools import product

import numpy as np

import cshogi


class MissingKingMoveGenerationTest(unittest.TestCase):
    def test_missing_side_has_only_real_pawn_drops(self):
        for sfen in (
            "4k4/9/9/9/9/9/9/9/9 b P 1",
            "9/9/9/9/9/9/9/9/4K4 w p 1",
        ):
            with self.subTest(sfen=sfen):
                board = cshogi.Board(sfen)
                moves = list(board.legal_moves)
                ranks = "bcdefghi" if board.turn == cshogi.BLACK else "abcdefgh"
                expected = {f"P*{file}{rank}" for file in range(1, 10) for rank in ranks}
                self.assertEqual(len(moves), len(expected))
                self.assertEqual({cshogi.move_to_usi(move) for move in moves}, expected)

    def test_missing_side_without_pieces_has_no_moves(self):
        for sfen in (
            "4k4/9/9/9/9/9/9/9/9 b - 1",
            "9/9/9/9/9/9/9/9/4K4 w - 1",
        ):
            with self.subTest(sfen=sfen):
                self.assertEqual(list(cshogi.Board(sfen).legal_moves), [])


class PackedPositionTest(unittest.TestCase):
    def test_wire_format(self):
        # Fixed wire data exercises both single-king headers and all four
        # two-bit board prefixes with no kings. Pb leaves pieces in the box.
        cases = (
            ("8+p/9/9/9/9/9/9/9/K8 w Pb 1",
             "a15203000000000000000000f09424499224494a29a5d65a5b6badbdf77efd7e"),
            ("8+p/9/9/9/9/9/9/9/K8 b Pb 1",
             "a05203000000000000000000f09424499224494a29a5d65a5b6badbdf77efd7e"),
            ("4k4/8+p/9/9/9/9/9/9/9 b Pb 1",
             "a2a406000000000000000000f09424499224494a29a5d65a5b6badbdf77efd7e"),
            ("4k4/8+p/9/9/9/9/9/9/9 w Pb 1",
             "a3a406000000000000000000f09424499224494a29a5d65a5b6badbdf77efd7e"),
            ("8+R/9/9/9/9/9/9/9/9 w Pb 1",
             "a5d20f000000000000000000004f499224499224a594526badadb5d6de7bbf7e"),
            ("9/8+p/9/9/9/9/9/9/9 b Pb 1",
             "a25203000000000000000000f09424499224494a29a5d65a5b6badbdf77efd7e"),
            ("8+p/9/9/9/9/9/9/9/9 w Pb 1",
             "a5d101000000000000000000f09424499224494a29a5d65a5b6badbdf77efd7e"),
            ("9/9/8+R/9/9/9/9/9/9 b Pb 1",
             "a2d13f000000000000000000004f499224499224a594526badadb5d6de7bbf7e"),
        )
        for sfen, expected in cases:
            with self.subTest(sfen=sfen):
                wire = bytes.fromhex(expected)
                packed = np.empty(1, dtype=cshogi.PackedSfen)
                cshogi.Board(sfen).to_psfen(packed)
                self.assertEqual(packed.tobytes(), wire)
                board = cshogi.Board()
                board.set_psfen(np.frombuffer(wire, dtype=cshogi.PackedSfen))
                self.assertEqual(board.sfen(), sfen)

                # HCP shares the 15-bit header but uses different piece codes.
                hcp = np.empty(1, dtype=cshogi.HuffmanCodedPos)
                board.to_hcp(hcp)
                self.assertEqual(int.from_bytes(hcp.tobytes()[:2], "little") & 0x7fff,
                                 int.from_bytes(wire[:2], "little") & 0x7fff)
                restored = cshogi.Board()
                restored.set_hcp(hcp)
                self.assertEqual(restored.sfen(), sfen)

    def test_single_king_header(self):
        ranks = (("9", 0), ("8P", 1))
        turns = (("b", 0), ("w", 1))
        for king, (rank, prefix), (side, turn) in product("Kk", ranks, turns):
            sfen = f"{rank}/9/9/9/4{king}4/9/9/9/9 {side} - 1"
            with self.subTest(sfen=sfen):
                packed = np.empty(32, dtype=np.uint8)
                cshogi.Board(sfen).to_psfen(packed)
                self.assertEqual(packed[0] & 1, turn)
                absent = packed[1] & 127 if king == "K" else packed[0] >> 1
                self.assertEqual(absent, 81 + prefix)
                board = cshogi.Board()
                board.set_psfen(packed)
                self.assertEqual(board.sfen(), sfen)

    def test_invalid_final_huffman_code(self):
        # The last byte holds a pawn (3 bits) and a gold (5 bits) in hand.
        sfen = "lns1kgsnl/1r5b1/1pppppppp/9/9/9/PPPPPPPPP/1B5R1/LNSGKGSNL w gp 1"
        board = cshogi.Board(sfen)
        for encode, decode in ((board.to_hcp, cshogi.Board().set_hcp),
                               (board.to_psfen, cshogi.Board().set_psfen)):
            with self.subTest(format=encode.__name__):
                data = np.empty(32, dtype=np.uint8)
                encode(data)
                data[-1] = 0x06  # Invalid in both formats.
                with self.assertRaisesRegex(RuntimeError, "incorrect Huffman code"):
                    decode(data)

    def test_invalid_king_fields(self):
        board = cshogi.Board()
        for black, white in ((0, 0), (83, 0), (81, 83)):
            wire = bytes([black << 1, white]) + bytes(30)
            with self.assertRaises(RuntimeError):
                board.set_psfen(np.frombuffer(wire, dtype=cshogi.PackedSfen))
            with self.assertRaises(RuntimeError):
                board.set_hcp(np.frombuffer(wire, dtype=cshogi.HuffmanCodedPos))


if __name__ == "__main__":
    unittest.main()
