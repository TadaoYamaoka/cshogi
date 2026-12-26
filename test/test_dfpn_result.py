import threading
import unittest

import cshogi
import cshogi.osl


# 1手詰め: G*5b
MATE1_SFEN = "4k4/9/4P4/9/9/9/9/9/4K4 b G 1"
# 5手詰め
MATE5_SFEN = "4k4/9/9/9/9/9/9/9/4K4 b 2R2B4G4S4N4L18P 1"
# 9手以上の詰み(ノード数100では証明できない)
MATE_LONG_SFEN = "4k4/9/9/9/9/9/9/9/4K4 b RBGSNLP 1"
# 王手する手段がない(不詰め)
NOMATE_SFEN = "4k4/9/9/9/9/9/9/9/4K4 b - 1"
# 歩打ちの王手のみで詰まない(不詰め)
NOMATE2_SFEN = "4k4/9/9/9/9/9/9/9/4K4 b P 1"
# 王手を続けると連続王手の千日手になり、攻めが尽きる(不詰め)
# 千日手を使わずに不詰めを示せる変化はない
PERPETUAL_CHECK_SFEN = "8k/9/9/6g+RG/9/9/9/9/K8 b - 1"
# 87手目から9手詰め(95手目で詰む)。93手目までには詰みがない
MATE9_AT_95_SFEN = "+P3+P2nl/1+R+B3gb1/p3sk3/P1Npsppp1/2+r1pn2p/6P2/3PPPS1P/1S2GK2L/L4G1L1 b G3Pn 87"


class DfPnResultTest(unittest.TestCase):
    CLASSES = (cshogi.DfPn, cshogi.osl.DfPn)

    def search(self, cls, sfen, **kwargs):
        dfpn = cls(**kwargs)
        board = cshogi.Board(sfen)
        found = dfpn.search(board)
        return dfpn, found

    def test_node_limit_range(self):
        for cls in self.CLASSES:
            solver = cls()
            for nodes in (0, 2**31 - 1, 2**31, 2**32 - 1):
                with self.subTest(cls=cls, nodes=nodes):
                    cls(nodes=nodes)
                    solver.set_max_search_node(nodes)
            for nodes in (-1, 2**32):
                with self.subTest(cls=cls, nodes=nodes):
                    with self.assertRaises(OverflowError):
                        cls(nodes=nodes)
                    with self.assertRaises(OverflowError):
                        solver.set_max_search_node(nodes)

    def test_constants(self):
        for cls in self.CLASSES:
            with self.subTest(cls=cls):
                self.assertEqual(cls.UNKNOWN, 0)
                self.assertEqual(cls.MATE, 1)
                self.assertEqual(cls.NO_MATE, 2)
                self.assertEqual(cls().result, cls.UNKNOWN)

    def test_mate(self):
        for cls in self.CLASSES:
            for sfen in (MATE1_SFEN, MATE5_SFEN, MATE_LONG_SFEN):
                with self.subTest(cls=cls, sfen=sfen):
                    dfpn, found = self.search(cls, sfen)
                    self.assertTrue(found)
                    self.assertEqual(dfpn.result, cls.MATE)

    def test_no_mate(self):
        for cls in self.CLASSES:
            for sfen in (NOMATE_SFEN, NOMATE2_SFEN):
                with self.subTest(cls=cls, sfen=sfen):
                    dfpn, found = self.search(cls, sfen)
                    self.assertFalse(found)
                    self.assertEqual(dfpn.result, cls.NO_MATE)

    def test_unknown_by_node_limit(self):
        for cls in self.CLASSES:
            with self.subTest(cls=cls):
                dfpn, found = self.search(cls, MATE_LONG_SFEN, nodes=100)
                self.assertFalse(found)
                self.assertEqual(dfpn.result, cls.UNKNOWN)
                self.assertGreater(dfpn.searched_node, 0)

    def test_result_is_reset(self):
        for cls in self.CLASSES:
            with self.subTest(cls=cls):
                dfpn = cls()
                dfpn.search(cshogi.Board(MATE5_SFEN))
                self.assertEqual(dfpn.result, cls.MATE)
                dfpn.search(cshogi.Board(NOMATE2_SFEN))
                self.assertEqual(dfpn.result, cls.NO_MATE)
                dfpn.set_max_search_node(100)
                dfpn.search(cshogi.Board(MATE_LONG_SFEN))
                self.assertEqual(dfpn.result, cls.UNKNOWN)

    def test_no_mate_by_perpetual_check(self):
        # 連続王手の千日手による反証は、探索深さの上限に依存しないので不詰め
        for cls in self.CLASSES:
            with self.subTest(cls=cls):
                dfpn, found = self.search(cls, PERPETUAL_CHECK_SFEN)
                self.assertFalse(found)
                self.assertEqual(dfpn.result, cls.NO_MATE)

    def test_osl_stop(self):
        board = cshogi.Board("1pG1B4/Gs+P6/pP7/n1ls5/3k5/nL4+r1b/1+p1p+R4/1S7/2N5K b SP2gn2l11p 1")
        solver = cshogi.osl.DfPn(nodes=100000)
        for defense in (False, True):
            search = solver.search_andnode if defense else solver.search
            if defense:
                board.push_usi("S*5d")
            before = board.sfen()
            done = threading.Event()

            def stop_search():
                while not done.wait(0.01):
                    solver.stop(True)

            worker = threading.Thread(target=stop_search)
            worker.start()
            try:
                self.assertFalse(search(board))
            finally:
                done.set()
                worker.join()
            self.assertEqual(solver.result, solver.UNKNOWN)
            self.assertLess(solver.searched_node, 90000)
            self.assertEqual(board.sfen(), before)
            self.assertTrue(solver.search(cshogi.Board(MATE1_SFEN)))

    def test_osl_missing_defender_king(self):
        for sfen, defense in (
            ("9/9/9/9/9/9/9/9/4K4 b G 1", False),
            ("4k4/9/9/9/9/9/9/9/9 w g 1", False),
            ("4k4/9/4P4/9/9/9/9/9/9 b G 1", True),
            ("9/9/9/9/9/9/4p4/9/4K4 w g 1", True),
        ):
            with self.subTest(sfen=sfen):
                solver = cshogi.osl.DfPn(nodes=256)
                board = cshogi.Board(sfen)
                if not defense:
                    self.assertEqual(solver.get_pv(board), [])
                self.assertTrue(solver.search(cshogi.Board(MATE1_SFEN)))
                search = solver.search_andnode if defense else solver.search
                self.assertFalse(search(board))
                self.assertEqual(solver.result, solver.UNKNOWN)
                self.assertEqual(solver.searched_node, 0)
                self.assertEqual(solver.get_pv(board), [])

    def test_osl_missing_attacker_king(self):
        solver = cshogi.osl.DfPn(nodes=256)
        board = cshogi.Board("4k4/9/4P4/9/9/9/9/9/9 b G 1")
        self.assertTrue(solver.search(board))
        self.assertEqual(list(map(cshogi.move_to_usi, solver.get_pv(board))), ["G*5b"])
        board.push_usi("G*5b")
        self.assertTrue(solver.search_andnode(board))
        self.assertEqual(solver.result, solver.MATE)

    def test_osl_root_defense_loop(self):
        # OSL の DfpnTestPawnCheckmate。ルートに記録された反復は不詰み。
        board = cshogi.Board("7n1/7k1/7+Pp/6+R2/9/9/9/9/2K6 w Pr2b4g4s3n4l15p 1")
        solver = cshogi.osl.DfPn(nodes=1500)
        self.assertFalse(solver.search_andnode(board))
        self.assertEqual(solver.result, solver.NO_MATE)
        self.assertEqual(solver.searched_node, 532)

    def test_osl_check_order(self):
        # 同じ升に利く桂、打った金と元からある金、王手を逃れる王手の順序。
        cases = (
            ("ln7/2P3k2/2p1pp3/P2s4p/1r2n1nP1/2spPP+b2/1P1PK1NpP/2SR1+ls2/L+p1G1g2L w b2g3p 120",
             2, "5e4g+ 5g6f G*7e"),
            ("1+P6+N/4+R4/2nS1p3/1g1sp1p1p/2pp1P3/2k1P1P1P/G2PBS3/L3G4/3K4L b GS2NL4Prbl2p 147",
             2, "G*8f 7f7g 9g8g"),
            ("l1BSR1g1l/k1S6/2gp1p+P+R1/Kpps4p/6p+B1/1PP6/P1nP4P/g2s5/7NL w 2N6Pgl 130",
             12, "G*8c 7b8c+ 7c8c 9d9e L*9d"),
            # 龍の前の角による開き王手と、玉に近い升から打つ後手の香。
            ("l6nl/3k1B+Rs1/p1np1pppp/2+S5b/4p1GR1/1pP6/PP2PPP1P/1S4S2/LN1GK2NL b 2GP2p 49",
             2, "4b5a+ 6b5a G*5b"),
            ("l8/1P6p/p1ns1kP1g/5p3/3p2pp1/1pKGP4/PL2+nP3/6S2/L+r3G2R w 4P2bg2s2nl2p 156",
             2, "L*7e 6f7e 8i8g"),
        )
        solver = cshogi.osl.DfPn(nodes=256)
        for sfen, nodes, expected in cases:
            with self.subTest(sfen=sfen):
                board = cshogi.Board(sfen)
                self.assertTrue(solver.search(board))
                self.assertEqual(solver.searched_node, nodes)
                self.assertEqual(cshogi.move_to_usi(solver.get_move(board)), expected.split()[0])
                self.assertEqual(" ".join(map(cshogi.move_to_usi, solver.get_pv(board))), expected)

    def test_osl_gold_effect_in_proof_estimation(self):
        # と金の利きを金の利きに含めると、134ノードの上限で不詰を確定できない。
        sfen = "9/9/1GK6/G4G3/3+s1+b+l2/3k5/9/2+P6/5S3 b Ls 1"
        solver, found = self.search(cshogi.osl.DfPn, sfen, nodes=134)
        self.assertFalse(found)
        self.assertEqual(solver.result, solver.NO_MATE)
        self.assertEqual(solver.searched_node, 110)

    def test_osl_lance_check_order(self):
        # 香の前の歩を突く王手は、同じ升への通常の王手より後に生成される。
        sfen = "ln1+P3n1/9/pNkpppp2/2p6/3l5/2PPP1P2/Pg3+b3/3Ks4/LNG3B2 b R2GSL6Pr2s 101"
        solver, found = self.search(cshogi.osl.DfPn, sfen, nodes=8192)
        self.assertTrue(found)
        self.assertEqual(solver.searched_node, 12584)

    def test_osl_lance_promotion_oracle(self):
        # 合駒を取った香で以前の証明をたどる。6f6h+ の移動元を 6g に補正する。
        sfen = "ln4snl/1+S7/p3+Rpk2/2p1P1gp1/1p3bp1p/2P1L4/PP3P2P/2K2S3/+bN3G1NL w RGSg5p 66"
        solver, found = self.search(cshogi.osl.DfPn, sfen, nodes=8192)
        self.assertTrue(found)
        self.assertEqual(solver.searched_node, 1907)

    def test_osl_root_move_with_dominance(self):
        # 8手後に同じ盤面で証明した G*1b より、ルートで選んだ 2c2b を優先する。
        board = cshogi.Board("7k1/2+P4r1/l3+Nsn+Rl/p1S1p1p1p/3S5/4PPP1P/P2+b+b1K2/2P2gS2/L7L b 2GN2Pgn5p 141")
        solver = cshogi.osl.DfPn(nodes=2048)
        self.assertTrue(solver.search(board))
        self.assertEqual(solver.searched_node, 756)
        self.assertEqual(cshogi.move_to_usi(solver.get_move(board)), "2c2b")
        line = solver.get_pv(board)
        self.assertEqual(len(line), 13)
        self.assertEqual(line[0], solver.get_move(board))

        # 同じ局面を再探索しても、前回のルートの証明は残さない。
        solver.set_max_search_node(0)
        self.assertFalse(solver.search(board))
        self.assertEqual(solver.get_move(board), cshogi.MOVE_NONE)
        self.assertEqual(solver.get_pv(board), [])

        for move in line:
            self.assertIn(move, board.legal_moves)
            board.push(move)
        self.assertTrue(board.is_check())
        self.assertFalse(list(board.legal_moves))

    def test_osl_root_defense_retry(self):
        # 応手を全幅で読み直すときも、初回に消費したノード数を含める。
        board = cshogi.Board("p2KR1k1l/2+L3s2/4p1np1/6p2/1Gsn4P/2PP+n1PP1/PP7/G1S3S2/L4G2L w R2BG6Pnp 114")
        solver = cshogi.osl.DfPn(nodes=2048)
        self.assertFalse(solver.search_andnode(board))
        self.assertEqual(solver.result, solver.UNKNOWN)
        self.assertEqual(solver.searched_node, 2044)
        solver.set_max_search_node(4096)
        self.assertTrue(solver.search_andnode(board))
        self.assertEqual(solver.searched_node, 2299)

        # 応手なしの結果は置換表に保存されないが、OSL は再探索する。
        board = cshogi.Board("4k4/4G4/4P4/9/9/9/9/9/4K4 w - 2")
        self.assertTrue(solver.search_andnode(board))
        self.assertEqual(solver.searched_node, 2)

    def test_unknown_by_depth_limit(self):
        # 探索深さの上限による打ち切りは不詰めの証明にならない
        for cls in self.CLASSES:
            with self.subTest(cls=cls):
                dfpn, found = self.search(cls, MATE5_SFEN, depth=1)
                self.assertFalse(found)
                self.assertEqual(dfpn.result, cls.UNKNOWN)

        # 3手詰めチェックの中での打ち切り
        # (OSLは深さ制限があると探索ノード数が大きくなるため対象外)
        dfpn, found = self.search(cshogi.DfPn, MATE5_SFEN, depth=3)
        self.assertFalse(found)
        self.assertEqual(dfpn.result, cshogi.DfPn.UNKNOWN)

    def test_andnode_unknown_by_depth_limit(self):
        for cls in self.CLASSES:
            with self.subTest(cls=cls):
                board = cshogi.Board(MATE5_SFEN)
                dfpn = cls()
                self.assertTrue(dfpn.search(board))
                board.push(dfpn.get_move(board))
                dfpn2 = cls(depth=1)
                self.assertFalse(dfpn2.search_andnode(board))
                self.assertEqual(dfpn2.result, cls.UNKNOWN)

                # 深さ制限で打ち切られても、それまでの探索ノード数を返す
                dfpn3 = cls(depth=3)
                self.assertFalse(dfpn3.search_andnode(board))
                self.assertEqual(dfpn3.result, cls.UNKNOWN)
                self.assertGreater(dfpn3.searched_node, 0)

    # 手数上限までに詰みが間に合わない場合の結果
    # (OSL版は手数上限と深さ制限を区別しないため、不詰めではなく未確定になる)
    DRAW_PLY_NO_MATE = {cshogi.DfPn: cshogi.DfPn.NO_MATE, cshogi.osl.DfPn: cshogi.osl.DfPn.UNKNOWN}

    def test_no_mate_by_draw_ply(self):
        # 対局の手数上限までに詰みが間に合わない場合は不詰め
        # (探索深さだけを制限した test_unknown_by_depth_limit と対になる)
        for cls in self.CLASSES:
            with self.subTest(cls=cls):
                dfpn, found = self.search(cls, MATE5_SFEN, draw_ply=3, nodes=10000)
                self.assertFalse(found)
                self.assertEqual(dfpn.result, self.DRAW_PLY_NO_MATE[cls])

                # 手数上限が間に合えば詰み
                dfpn, found = self.search(cls, MATE5_SFEN, draw_ply=5)
                self.assertTrue(found)
                self.assertEqual(dfpn.result, cls.MATE)

    def test_andnode_draw_ply(self):
        # 受け方の応手が4手目、詰ます手が5手目
        for cls in self.CLASSES:
            for draw_ply, mate in ((4, False), (5, True)):
                with self.subTest(cls=cls, draw_ply=draw_ply):
                    board = cshogi.Board(MATE5_SFEN)
                    for usi in ("R*5c", "5a4a", "5c4c+"):
                        board.push_usi(usi)
                    dfpn = cls(draw_ply=draw_ply, nodes=10000)
                    self.assertEqual(dfpn.search_andnode(board), mate)
                    self.assertEqual(dfpn.result, cls.MATE if mate else self.DRAW_PLY_NO_MATE[cls])

    def test_mate1_draw_ply(self):
        # 5手目に1手詰め
        sfen = MATE1_SFEN.rsplit(" ", 1)[0] + " 5"
        for cls in self.CLASSES:
            for draw_ply, mate in ((4, False), (5, True)):
                with self.subTest(cls=cls, draw_ply=draw_ply):
                    dfpn, found = self.search(cls, sfen, draw_ply=draw_ply, nodes=10000)
                    self.assertEqual(found, mate)
                    self.assertEqual(dfpn.result, cls.MATE if mate else self.DRAW_PLY_NO_MATE[cls])

    def test_mate1_evading_check_at_last_ply(self):
        # 最終許容手(1手目)で、自玉への王手を解除しながら詰ます(2c1b、1d1b+)
        sfen = "8k/4K3r/7G1/8R/9/9/9/9/9 b - 1"
        for cls in self.CLASSES:
            for draw_ply in (1, 2):
                with self.subTest(cls=cls, draw_ply=draw_ply):
                    board = cshogi.Board(sfen)
                    dfpn = cls(draw_ply=draw_ply, nodes=256)
                    self.assertTrue(dfpn.search(board))
                    self.assertEqual(dfpn.result, cls.MATE)
                    pv = [cshogi.move_to_usi(m) for m in dfpn.get_pv(board)]
                    self.assertEqual(len(pv), 1)
                    self.assertIn(pv[0], ("2c1b", "1d1b+"))

    def test_pv_within_draw_ply(self):
        # 最終許容手での1手詰め(3a1c+)を証明した場合、PVも手数上限を超えない
        sfen = "5RB1k/9/7Kr/9/9/8L/9/9/4G4 b G 1"
        for cls in self.CLASSES:
            with self.subTest(cls=cls):
                board = cshogi.Board(sfen)
                dfpn = cls(draw_ply=1, nodes=256)
                self.assertTrue(dfpn.search(board))
                self.assertEqual(dfpn.result, cls.MATE)
                self.assertEqual(dfpn.get_pv(board), [dfpn.get_move(board)])

    def test_no_mate_when_only_defender_move_is_cut(self):
        # 探索深さとdraw_plyの間に受け方の手しかない場合は、深さを増やしても詰ませられないので不詰め
        for depth in (1, 2):
            with self.subTest(depth=depth):
                dfpn, found = self.search(cshogi.DfPn, MATE5_SFEN, depth=depth, draw_ply=2)
                self.assertFalse(found)
                self.assertEqual(dfpn.result, cshogi.DfPn.NO_MATE)

    def test_game_ply_overflow(self):
        # 手数がINT_MAXでも、手数上限を超えて詰みとしない
        INT_MAX = 2147483647
        dfpn, found = self.search(cshogi.DfPn, MATE1_SFEN.rsplit(" ", 1)[0] + f" {INT_MAX}", draw_ply=10)
        self.assertFalse(found)
        self.assertEqual(dfpn.result, cshogi.DfPn.NO_MATE)

        # draw_ply=INT_MAXでも内部の上限(+1)が溢れない
        for cls in self.CLASSES:
            with self.subTest(cls=cls):
                dfpn, found = self.search(cls, MATE1_SFEN, draw_ply=INT_MAX)
                self.assertTrue(found)
                self.assertEqual(dfpn.result, cls.MATE)
                dfpn = cls()
                dfpn.set_draw_ply(INT_MAX)
                self.assertTrue(dfpn.search(cshogi.Board(MATE1_SFEN)))
                self.assertEqual(dfpn.result, cls.MATE)

        # INT_MAX手目からはPVの復元でも着手しない
        for cls in self.CLASSES:
            with self.subTest(cls=cls):
                sfen = MATE1_SFEN.rsplit(" ", 1)[0] + f" {INT_MAX}"
                dfpn, found = self.search(cls, sfen, draw_ply=INT_MAX)
                self.assertFalse(found)
                self.assertEqual(dfpn.result, cls.UNKNOWN)
                self.assertEqual(dfpn.get_pv(cshogi.Board(sfen)), [])
                self.assertEqual(dfpn.get_move(cshogi.Board(sfen)), 0)

        # 手数とdraw_plyがともにINT_MAX付近の場合
        # Positionの手数はintのため、INT_MAX手目は探索できず未確定になる(誤ってMATEにしない)
        base = MATE5_SFEN.rsplit(" ", 1)[0]
        for cls in self.CLASSES:
            for ply, expected in ((INT_MAX - 5, cls.MATE),
                                  (INT_MAX - 4, cls.UNKNOWN),
                                  (INT_MAX - 1, self.DRAW_PLY_NO_MATE[cls]),
                                  (INT_MAX, cls.UNKNOWN)):
                with self.subTest(cls=cls, ply=ply):
                    dfpn, found = self.search(cls, f"{base} {ply}", draw_ply=INT_MAX, nodes=10000)
                    self.assertEqual(found, expected == cls.MATE)
                    self.assertEqual(dfpn.result, expected)
                    pv = dfpn.get_pv(cshogi.Board(f"{base} {ply}"))
                    if found:
                        self.assertEqual(len(pv), 5)
                    else:
                        # 探索で確定しなかった局面から、手数上限を超えて着手しない
                        self.assertLessEqual(len(pv), INT_MAX - ply)

        board = cshogi.Board(MATE5_SFEN)
        board.push_usi("R*5c")
        board = cshogi.Board(board.sfen().rsplit(" ", 1)[0] + f" {INT_MAX}")
        dfpn = cshogi.DfPn(draw_ply=10)
        self.assertFalse(dfpn.search_andnode(board))
        self.assertEqual(dfpn.result, cshogi.DfPn.NO_MATE)

    def test_no_mate_by_reused_proof_beyond_draw_ply(self):
        # 浅い手数で証明された詰みを、残り手数の少ない深い手数で再利用しない
        for draw_ply, expected in ((93, cshogi.DfPn.NO_MATE), (94, cshogi.DfPn.NO_MATE), (95, cshogi.DfPn.MATE)):
            with self.subTest(draw_ply=draw_ply):
                dfpn, found = self.search(cshogi.DfPn, MATE9_AT_95_SFEN, draw_ply=draw_ply, nodes=10000)
                self.assertEqual(found, expected == cshogi.DfPn.MATE)
                self.assertEqual(dfpn.result, expected)
                if found:
                    pv = dfpn.get_pv(cshogi.Board(MATE9_AT_95_SFEN))
                    self.assertLessEqual(len(pv), draw_ply - 87 + 1)

    def test_osl_proof_must_fit_remaining_plies(self):
        # G*6a 5a4a の3手詰めを、G*6a 5a5b S*4a 5b4a の残り1手で使えない。
        for defense in (False, True):
            board = cshogi.Board("2G1k4/5s3/3gpp1+P1/1p7/9/9/9/9/1K7 b BG2S 1")
            if defense:
                board.push_usi("G*6a")
            start = board.sfen()
            solver = cshogi.osl.DfPn(nodes=4096)
            search = solver.search_andnode if defense else solver.search
            for draw_ply in (5, 6, 7):
                with self.subTest(defense=defense, draw_ply=draw_ply):
                    solver.set_draw_ply(draw_ply)
                    mate = draw_ply == 7
                    self.assertEqual(search(board), mate)
                    self.assertEqual(solver.result, solver.MATE if mate else solver.UNKNOWN)
                    if mate:
                        self.assertEqual(len(solver.get_pv(board)), 7 - int(defense))
                    self.assertEqual(board.sfen(), start)

    def test_reuse_proof_within_remaining_plies(self):
        # 浅い手数で証明された詰みも、証明に必要な手数が残り手数に収まれば再利用する
        # (再利用しないと、このノード数では解けない)
        sfen = "1G1+S2bnl/7g1/2p3p2/7PP/1pk2+rPp1/P8/LPSs+s1N2/1KP3+n2/1N7 w rb2g2l8p 180"
        dfpn, found = self.search(cshogi.DfPn, sfen, nodes=2500)
        self.assertTrue(found)
        self.assertEqual(dfpn.result, cshogi.DfPn.MATE)

        # 3手読みの末端の1手詰めは、詰ます手に必要な駒だけを証明駒にする
        # (攻め側の持ち駒をすべて証明駒にすると、このノード数では解けない)
        sfen = "6+S2/9/p1n+Rpp1k1/8p/2S3pp1/5L3/PP1+n1P1GP/GpPG1S1L+b/LN1K5 b BGNL4Prs2p 143"
        dfpn, found = self.search(cshogi.DfPn, sfen, nodes=2000)
        self.assertTrue(found)
        self.assertEqual(dfpn.result, cshogi.DfPn.MATE)

        # 3手読みの末端で証明済みの子局面は、その証明を維持する
        sfen = "l2+R4l/2S2sk2/n1p1p1gp1/p1s5b/1p1P1NP1p/2P1S4/PP2P3P/2GK1G3/LN5RL b GN5Pb 79"
        dfpn, found = self.search(cshogi.DfPn, sfen, nodes=7000)
        self.assertTrue(found)
        self.assertEqual(dfpn.result, cshogi.DfPn.MATE)

        sfen = "ln6l/6k2/1P1p3pn/p4sp1p/4p3n/3P2PR1/P+pNS1ps1P/3B5/L2GK3L b R3G4Pbsp 97"
        dfpn, found = self.search(cshogi.DfPn, sfen, nodes=8000)
        self.assertTrue(found)
        self.assertEqual(dfpn.result, cshogi.DfPn.MATE)

        # 3手読みで全応手が詰んだとき、受け側の局面にある証明を維持する
        sfen = "ln1g4l/3k5/3ppN2b/p1ps1G2p/4n1+R2/1PP6/P1NPPS2P/1pGS1G3/L3KP2L b RBSP4p 85"
        dfpn, found = self.search(cshogi.DfPn, sfen, nodes=5050)
        self.assertTrue(found)
        self.assertEqual(dfpn.result, cshogi.DfPn.MATE)

    def test_andnode_mated_after_draw_ply(self):
        # 5手目のG*5bで詰んだ局面。最終手が手数上限を超えていれば詰みとしない
        board = cshogi.Board(MATE1_SFEN.rsplit(" ", 1)[0] + " 5")
        board.push_usi("G*5b")
        for draw_ply, expected in ((4, cshogi.DfPn.NO_MATE), (5, cshogi.DfPn.MATE)):
            with self.subTest(draw_ply=draw_ply):
                dfpn = cshogi.DfPn(draw_ply=draw_ply)
                self.assertEqual(dfpn.search_andnode(board), expected == cshogi.DfPn.MATE)
                self.assertEqual(dfpn.result, expected)

    def test_draw_ply_equal_to_depth_limit(self):
        # 探索深さと手数上限が同じ手数の場合は、手数上限による打ち切りとして扱う
        dfpn, found = self.search(cshogi.DfPn, MATE5_SFEN, depth=3, draw_ply=3)
        self.assertFalse(found)
        self.assertEqual(dfpn.result, cshogi.DfPn.NO_MATE)

    def test_andnode(self):
        for cls in self.CLASSES:
            with self.subTest(cls=cls):
                board = cshogi.Board(MATE5_SFEN)
                dfpn = cls()
                self.assertTrue(dfpn.search(board))
                board.push(dfpn.get_move(board))
                dfpn2 = cls()
                self.assertTrue(dfpn2.search_andnode(board))
                self.assertEqual(dfpn2.result, cls.MATE)


if __name__ == "__main__":
    unittest.main()
