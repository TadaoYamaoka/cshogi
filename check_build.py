#!/usr/bin/env python3
"""ビルドしてインストールした cshogi を確かめる。

    python check_build.py

  1. デバッグ用の assert が残っていないか (残っていると詰み探索などが数倍遅くなる)
  2. この CPU で動かない命令 (AVX2 / BMI など) が入っていないか (objdump があるときだけ)
  3. 決まった局面で、合法手の数や詰みの結果が本家の cshogi と同じになるか

1 と 2 は cshogi を import せずに調べるので、CPU に合わないビルドでも原因を表示できる。
問題がなければ終了コード 0、あれば 1。
"""
import collections
import importlib.machinery
import importlib.util
import os
import platform
import re
import shutil
import subprocess
import sys
import zlib
from pathlib import Path

# このファイルは cshogi のソースの隣に置かれるので、そのままだとインストールした cshogi ではなく
# ソースのフォルダを import してしまう。このフォルダを検索先から外す。
_HERE = Path(__file__).resolve().parent
sys.path = [p for p in sys.path if Path(p or os.curdir).resolve() != _HERE]

# 本家の cshogi 1.3.4 (パッチなし、AVX2) で作った値。本家が仕様を変えたら --print で作り直す。
EXPECTED = {
    "perft(平手, 4)": 719731,
    "合法手 (最多の局面)": 593,
    "合法手の合計": 364441,
    "王手の局面": 238,
    "1 手詰め": 113,
    "3 手詰め": 177,
    "dfpn の詰み": 37,
    "hcp / psfen の往復": 15394,
    "終局図の CRC": 771964764,
}

BMI = {"andn", "bextr", "blsi", "blsmsk", "blsr", "bzhi", "pdep", "pext", "rorx", "sarx", "shlx", "shrx", "mulx"}
AVX2 = {"vpbroadcastb", "vpbroadcastw", "vpbroadcastd", "vpbroadcastq", "vbroadcasti128", "vperm2i128", "vpermq",
        "vpermd", "vpermps", "vpermpd", "vinserti128", "vextracti128", "vpmaskmovd", "vpmaskmovq", "vpsllvd",
        "vpsllvq", "vpsrlvd", "vpsrlvq", "vpsravd", "vpblendd"}
AVX1_YMM = {"vptest", "vperm2f128", "vpermilps", "vpermilpd"}    # ymm でも AVX だけで動く vp〜


def find_module():
    """import せずに、インストールされた _cshogi (.pyd / .so) を探す。"""
    spec = importlib.util.find_spec("cshogi")
    if spec is None or not spec.submodule_search_locations:
        return None
    for d in spec.submodule_search_locations:
        for suffix in importlib.machinery.EXTENSION_SUFFIXES:
            p = Path(d) / ("_cshogi" + suffix)
            if p.is_file():
                return p
    return None


def cpu_has_avx2():
    """CPU が AVX2 に対応しているか。分からなければ None。"""
    if platform.machine().lower() not in ("x86_64", "amd64"):
        return None
    if sys.platform == "win32":
        import ctypes
        return bool(ctypes.windll.kernel32.IsProcessorFeaturePresent(40))    # PF_AVX2_INSTRUCTIONS_AVAILABLE
    try:
        return "avx2" in Path("/proc/cpuinfo").read_text().split()
    except OSError:
        return None


def find_objdump():
    return shutil.which("objdump") or next(
        (p for p in (rf"C:\msys64\{e}\bin\objdump.exe" for e in ("ucrt64", "mingw64")) if os.path.isfile(p)), None)


def newer_instructions(objdump, path):
    """AVX2 / BMI / FMA の命令を数える。逆アセンブルできなければ None。"""
    r = subprocess.run([objdump, "-d", "--no-show-raw-insn", str(path)],
                       capture_output=True, text=True, errors="replace")
    count, total = collections.Counter(), 0
    for m in re.finditer(r"^\s*[0-9a-f]+:\s+(\S+)[ \t]*(.*)$", r.stdout, re.M):
        name, operands = m.groups()
        total += 1
        if (name in BMI or name in AVX2 or name.startswith(("vgather", "vpgather")) or re.match(r"vfn?m(add|sub)", name)
                or (name.startswith("vp") and "%ymm" in operands and name not in AVX1_YMM)):
            count[name] += 1
    return count if r.returncode == 0 and total else None


def compute():
    """決まった局面での結果。王手中に mate_move_in_1ply() を呼ぶなどの、本家が想定しない呼び方はしない。"""
    import cshogi
    import numpy as np

    b, out = cshogi.Board(), {}

    def perft(depth):
        moves = list(b.legal_moves)
        if depth == 1:
            return len(moves)
        n = 0
        for m in moves:
            b.push(m)
            n += perft(depth - 1)
            b.pop()
        return n

    out["perft(平手, 4)"] = perft(4)
    b.set_sfen("R8/2K1S1SSk/4B4/9/9/9/9/9/1L1L1L3 b RBGSNLP3g3n17p 1")
    out["合法手 (最多の局面)"] = perft(1)

    # 乱数で進めた対局。Python の版で変わらないように、乱数は自前で作る
    seed, moves_total, checks, mate1, mate3, dfpn_mate, roundtrip, crc = 1, 0, 0, 0, 0, 0, 0, 0
    dfpn = cshogi.DfPn(15, 20000, 32767)
    copy, hcp, psfen = cshogi.Board(), np.zeros(32, np.uint8), np.zeros(32, np.uint8)
    for _ in range(40):
        b.reset()
        for ply in range(200):
            moves = sorted(b.legal_moves)
            if not moves:
                break
            moves_total += len(moves)
            if b.is_check():
                checks += 1
            else:
                mate1 += b.mate_move_in_1ply() != 0
                mate3 += b.mate_move(3) != 0
                if ply % 10 == 0:
                    dfpn_mate += bool(dfpn.search(b))
            b.to_hcp(hcp)
            copy.set_hcp(hcp)
            roundtrip += copy.zobrist_hash() == b.zobrist_hash()
            b.to_psfen(psfen)
            copy.set_psfen(psfen)
            roundtrip += copy.zobrist_hash() == b.zobrist_hash()
            seed = (seed * 6364136223846793005 + 1442695040888963407) % 2 ** 64
            b.push(moves[(seed >> 33) % len(moves)])
        crc = zlib.crc32(b.sfen().encode(), crc)
    out.update({"合法手の合計": moves_total, "王手の局面": checks, "1 手詰め": mate1, "3 手詰め": mate3,
                "dfpn の詰み": dfpn_mate, "hcp / psfen の往復": roundtrip, "終局図の CRC": crc})
    return out


def main():
    if "--print" in sys.argv[1:]:
        for k, v in compute().items():
            print(f'    "{k}": {v},')
        return 0

    path = find_module()
    if path is None:
        print("[NG] cshogi が見つかりません。venv を activate して、wheel を pip install してください。")
        return 1
    print(f"調べるファイル: {path}")
    ok = True

    if b"isOK()" in path.read_bytes():
        ok = False
        print("[NG] assert が残っています (古い setup.py でビルドしたもの)。新しいパッチでビルドし直してください。")
    else:
        print("[OK] assert は残っていません")

    avx2, objdump = cpu_has_avx2(), find_objdump()
    print(f"     この CPU の AVX2: {'不明' if avx2 is None else 'あり' if avx2 else 'なし'}")
    count = newer_instructions(objdump, path) if objdump and avx2 is not None else None
    if count is None:
        print("[--] 命令の確認は飛ばしました (objdump がないか、x86-64 ではありません)")
    elif not count:
        print("[OK] AVX2 / BMI / FMA の命令は入っていません")
    else:
        names = ", ".join(f"{k} {v} 個" for k, v in count.most_common(3))
        if avx2:
            print(f"[OK] AVX2 などの命令が入っています ({names})。AVX2 のない CPU では動きません")
        else:
            print(f"[NG] この CPU で動かない命令が入っています ({names})")
            print("     CSHOGI_MARCH を設定していないか確かめて、ビルドし直してください。")
            return 1    # import すると落ちるので、ここで終わる

    print("     局面の結果を比べています...", flush=True)
    got = compute()
    diff = [k for k in EXPECTED if got.get(k) != EXPECTED[k]]
    for k in diff:
        print(f"[NG] {k}: {got.get(k)} (本家は {EXPECTED[k]})")
    if diff:
        ok = False
    else:
        print(f"[OK] {len(EXPECTED)} 項目すべて、本家と同じ結果です")
    print("問題ありません" if ok else "問題があります (上の [NG])")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
