"""
Windows Smart App Control 対策

pioarduino は penv/Scripts/esptool.exe を使ってビルド成果物を生成・書き込みするが、
この exe は未署名のため Windows の Smart App Control にブロックされる。

    'C:\\Users\\...\\penv\\Scripts\\esptool.exe' was blocked by your
    organization's Device Guard policy.

esptool そのものは Python モジュールとして同じ penv に入っており、
署名済みの python.exe 経由なら問題なく動く（esptool v5.3.0 で確認済み）。

そこで SCons の変数を「python -m esptool」に差し替える。
PlatformIO 公式の espressif32 が esptool.py を使っていたのと同じ方式で、
セキュリティ設定は一切変更しない。

platformio.ini の [env]（全環境の共通設定）から post スクリプトとして読み込む。

なお firmware.factory.bin（量産書き込み用の全部入りバイナリ）の生成だけは、
プラットフォーム側が SCons を経由せず直接 esptool.exe を呼ぶため差し替えが効かず、
ビルドの最後にエラー表示が出る。firmware.bin は正常に生成され、
書き込みにも影響しないので無視してよい。
"""

import os
import subprocess
import sys

Import("env")  # noqa: F821  (SCons が注入する)


def _find_python():
    """esptool モジュールを実行できる python.exe を探す"""
    candidates = [
        env.subst("$PYTHONEXE"),  # noqa: F821
        os.path.join(
            os.path.expanduser("~"), ".platformio", "penv", "Scripts", "python.exe"
        ),
        sys.executable,
    ]
    for exe in candidates:
        if not exe or not os.path.isfile(exe):
            continue
        try:
            r = subprocess.run(
                [exe, "-m", "esptool", "version"],
                capture_output=True,
                text=True,
                timeout=60,
            )
            if r.returncode == 0:
                return exe, r.stdout.strip().splitlines()[0]
        except Exception:
            continue
    return None, None


python_exe, version = _find_python()

if python_exe is None:
    print("[fix_esptool] python -m esptool を実行できる python が見つからない。"
          "差し替えをスキップする。")
else:
    esptool_cmd = '"%s" -m esptool' % python_exe
    env.Replace(  # noqa: F821
        OBJCOPY=esptool_cmd,
        ERASETOOL=esptool_cmd,
        UPLOADER=esptool_cmd,
    )
    print("[fix_esptool] esptool.exe -> python -m esptool に差し替えた (%s)" % version)
