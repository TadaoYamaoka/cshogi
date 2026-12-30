import unittest

import numpy as np

import cshogi
import cshogi.dlshogi as dlshogi


class TestDlshogi(unittest.TestCase):
    def test_nyugyoku_remaining_count_and_score(self):
        self.addCleanup(dlshogi.use_nyugyoku_features, dlshogi.FEATURES2_NUM > 57)
        dlshogi.use_nyugyoku_features(True)

        # Reuse the buffers to check that each call clears previous features.
        f1 = np.zeros((dlshogi.FEATURES1_NUM, 9, 9), dtype=np.float32)
        f2 = np.full((dlshogi.FEATURES2_NUM, 9, 9), -1, dtype=np.float32)

        # Channels 58 and 68 represent zero remaining pieces and points.
        for sfen, channels in [
            ("4k4/9/9/9/9/9/9/9/4K4 b 2R2B4G3S 1", [69]),
            ("4k4/9/9/9/9/9/9/9/4K4 b 2R2B4G4S 1", [68]),
            ("4k4/9/9/9/9/9/9/9/4K4 b 2R2B4G4SN 1", [68]),
            ("+P+P+P+P+P+P+P+P+P/9/9/9/9/9/9/9/K7k b - 1", [59, 87]),
            ("+P+P+P+P+P+P+P+P+P/+P8/9/9/9/9/9/9/K7k b - 1", [58, 86]),
            ("+P+P+P+P+P+P+P+P+P/+P+P7/9/9/9/9/9/9/K7k b - 1", [58, 85]),
        ]:
            with self.subTest(sfen=sfen):
                dlshogi.make_input_features(cshogi.Board(sfen), f1, f2)
                expected = np.zeros_like(f2)
                expected[channels] = 1
                np.testing.assert_array_equal(f2[57:88], expected[57:88])
