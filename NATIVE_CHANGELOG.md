# cshogi パッチの履歴

使い方は `NATIVE_README.md` にあります。ここには、変更の履歴と確かめたことの記録を、新しい順に残します。
これより前の移植の記録は、`-l1x` の `L1X_CHANGELOG.md` にあります。

## レビューで見つかったところの修正 (2026-12-24)

cshogi 03946875 (1.3.4) 用のままです。計算結果は変わりませんが、**速くするにはビルドし直しが必要です**。

### 直したところ

- **Windows の gcc (mingw32) でビルドすると、デバッグ用の `assert` が残っていた**のを直しました (`-DNDEBUG` を追加)。
  詰み探索が約 5 倍、dfpn が約 4 倍遅くなっていました。王手されている局面で `mate_move_in_1ply()` を呼ぶと、
  本家は 0 を返しますが、Python ごと落ちていました。
- **同じフォルダでビルドし直すと、前の設定でコンパイルした結果がそのまま使われていた**のを、必ずコンパイルし直すようにしました。
- **AVX2 のコードを使うかどうかを、`CSHOGI_MARCH` に合わせて自動で決める**ようにしました。環境変数 `CSHOGI_AVX2` はなくなりました
  (設定しても無視されます)。前は `CSHOGI_MARCH=sandybridge` と `CSHOGI_AVX2=1` を同時に指定できてしまい、Sandy Bridge で動かないものができました。

### 整理したところ

- 本家の書き方を残して、必要な行だけを変えました。
- バージョンは、本家の番号に `+native` を足す形にしました。
- `-Wno-enum-constexpr-conversion` は、本家と同じく常に付けます。
- MSVC の設定は本家と同じ (AVX2) に戻しました。
- `check_build.py`、`NATIVE_README.md`、この履歴を足しました。

### 確かめたこと (Linux、Python 3.13、gcc 13)

- `native` (AVX2 あり)・`sandybridge`・mingw32 と同じ最適化のフラグの 3 通りで、`check_build.py` に問題がなく、
  本家の `test/` のうちエンジンや棋譜ファイルなしで動くテストも、本家と同じ結果でした (`test_nyugyoku.py` の 1 件は、本家でも同じエラーになります)。
- mingw32 と同じフラグでの時間 (前 → 今): 1 手詰め + 3 手詰め 68.6 → 14.1 ms、dfpn 6.7 → 1.6 ms、ランダム対局 35.9 → 23.3 ms。
  `set_psfen` と `legal_moves` はほぼ同じです。
- setuptools の mingw32 の手順のまま、MinGW の gcc 13 で `src/` をコンパイルし、assert がないこと、
  `sandybridge` で AVX2 / BMI の命令が入らないことを確かめました。Python を使う部分とリンクは、Windows ではまだ試していません。
