# cshogi を自分の CPU 向けにビルドするパッチ

本家の cshogi は AVX2 が前提なので、AVX2 のない CPU (Sandy Bridge / Ivy Bridge など) では動きません。
このパッチを当てると、使う CPU に合わせてビルドできます。Windows の gcc (MSYS2) にも対応しています。
**指し手の生成や詰みの結果は、本家と同じです。**

- 対象: [cshogi](https://github.com/TadaoYamaoka/cshogi) 03946875 (1.3.4)
- 変更の履歴: `NATIVE_CHANGELOG.md`

| ファイル | 中身 |
|---|---|
| `setup.py` | コンパイラの設定と、バージョンの末尾の `+native` |
| `src/common.hpp` | AVX2 のコードを使うかどうかを、コンパイラの設定から決める |
| `check_build.py` | ビルドした cshogi を確かめるスクリプト (新しいファイル) |

## ビルド (Windows、MSYS2 の gcc)

本家のソースにこのフォルダの中身を上書きしてから、venv を activate したコマンドプロンプトで実行します。
MSYS2 の入れ方は、PsvTools の README の「4b. cshogi を自分の CPU 向けにビルドする」にあります。

```bat
cd /d C:\path\to\cshogi-master
set PATH=C:\msys64\ucrt64\bin;%PATH%
echo [build_ext]> setup.cfg
echo compiler=mingw32>> setup.cfg
pip wheel . -w dist --no-deps
dir dist
pip install --force-reinstall --no-deps dist\cshogi-XXXX.whl
python check_build.py
```

- `--force-reinstall` は、同じバージョンの cshogi が入っていても入れ替えるために付けています。
- 最後に「問題ありません」と出れば完了です。

## 設定

環境変数 `CSHOGI_MARCH` で、どの CPU 向けにするかを変えられます。値は gcc / clang の `-march=` と同じです。

| 値 | 意味 |
|---|---|
| (なし) | `native`。ビルドした PC の CPU に合わせる |
| `sandybridge` | AVX まで。AVX2 のある PC で、ない PC 用に作るとき |
| `x86-64-v2` | SSE4.2 まで。これより古い指定 (`x86-64` など) はコンパイルエラーになる |

AVX2 のコードは、指定した CPU に AVX2 があれば自動で使います。

## 注意

- **`native` で作った wheel は、ほかの PC で動くとは限りません。** 配るときは `CSHOGI_MARCH` を指定してください。
- **`pip install -U cshogi` はしないでください。** 本家の新しい版があると、AVX2 が必要な版に置き換わります。
- Visual Studio (MSVC) でビルドすると、本家と同じ AVX2 用になります。AVX2 のない CPU 用には gcc を使ってください。

## check_build.py

1. デバッグ用の `assert` が残っていないか
2. この CPU で動かない命令 (AVX2 / BMI など) が入っていないか (`objdump` が見つかるときだけ。MSYS2 の gcc と一緒に入ります)
3. 決まった局面 (平手の 4 手先まで、合法手が 593 個の局面、乱数で進めた 40 局) で、合法手の数・王手・詰み・局面の変換が本家と同じか

1 と 2 は cshogi を import する前に調べます。CPU に合わない cshogi でも、落ちずに原因が出ます。

## 本家の新しい版に合わせるとき

1. 新しい `setup.py` と `src/common.hpp` に、同じ変更を入れます。どちらも本家の行をほぼそのまま残しているので、
   `diff` で足した行が分かります。バージョンの番号は本家のものに `+native` が付くので、書き換えは不要です。
2. ビルドして `check_build.py` を実行します。3 で違いが出たら、本家の仕様が変わったのか、パッチの問題なのかを見分けます。
   パッチなしの本家を AVX2 のある PC でビルドし、`python check_build.py --print` の値と比べてください。
   本家の仕様が変わっていたら、その値で `EXPECTED` を書き換えます。
