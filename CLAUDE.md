# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## このリポジトリについて

M5Stack CoreS3 上で動く「スタックチャン」（卓上ロボット）を AI 対話ロボットにするプロジェクト。
コメント・ドキュメント・コミットメッセージはすべて日本語。それに合わせること。

構成は **ファーム（C++ / PlatformIO）と、PC 上の中継サーバー（Node.js）の2本立て**。

```
スタックちゃん ──HTTP──▶ server/ (Node.js, PC上) ──▶ Gemini API
(M5Stack CoreS3)          /chat  → 返事テキスト + 表情
                          /tts   → 24kHz/16bit/mono の生PCM
```

APIキーはサーバー側にのみ置き、ファームには埋め込まない。

## コマンド

**`pio` コマンドは直接使えない。** Windows の Smart App Control が未署名の `pio.exe` を
ブロックするため、必ず Python 経由で呼ぶ（機能は同じ）。

```bash
PIO="$USERPROFILE/.platformio/penv/Scripts/python.exe"

"$PIO" -m platformio run              # ビルドのみ（実機なしでOK）
"$PIO" -m platformio run -t upload    # ビルドして書き込み
"$PIO" -m platformio run -e servo-test -t upload   # サーボ確認用ファームを焼く
"$PIO" -m platformio device list      # 接続中のポート一覧
```

**書き込みには `PYTHONIOENCODING=utf-8` が要る。** このPCではユーザー環境変数に
設定済みだが、無い環境ではコマンドの先頭に付けること。付けないと esptool の進捗バーを
cp932 に変換できず `UnicodeEncodeError` で落ちる。ブートローダの書き込み中に落ちると
画面が真っ暗になるが、焼き直せば直る（NOTES.md 参照）。

PowerShell では `& "$env:USERPROFILE\.platformio\penv\Scripts\python.exe" -m platformio run`

シリアルログの読み取りは自作スクリプトを使う（`pio device monitor` より取りこぼしが少ない）:

```bash
python tools/readserial.py 30         # COMポートを30秒読む
```

サーバー:

```bash
cd server && npm start                # node --env-file=.env server.js
curl http://localhost:3000/health     # 疎通確認
```

**スタックちゃんより先にサーバーを起動しておくこと。**

テストは未整備（`test/` は PlatformIO の雛形のみ）。

## 設定ファイル

| ファイル | 中身 | git |
|---|---|---|
| `include/secrets.h` | `WIFI_SSID` / `WIFI_PASSWORD` / `SERVER_URL` | 除外。雛形は `.example` |
| `server/.env` | `GEMINI_API_KEY` / `GEMINI_MODEL` / `TTS_MODEL` / `TTS_VOICE` | 除外。雛形は `.example` |

**PC の LAN IP が変われば `secrets.h` の `SERVER_URL` を直して焼き直しが要る。**
逆に、人格（`SYSTEM_PROMPT`）・モデル・声の変更は**サーバー再起動だけで済み、焼き直し不要**。

## 構成

- `src/main.cpp` — 本体のすべて。約580行の単一ファイル
- `src/servo_test.cpp` — サーボ単体の動作確認。`servo-test` 環境でのみビルドされる
- `server/server.js` — 中継サーバー。依存は `@google/genai` のみ、フレームワーク無し
- `fix_esptool.py` — ビルド後スクリプト。`esptool.exe` を `python -m esptool` に差し替える
- `NOTES.md` — 環境・ハマりどころ・実測値。**作業前に読む価値がある**
- `TODO.md` — 残作業のリスト

`platformio.ini` は pioarduino 版プラットフォームを使っている。公式 espressif32 は
arduino-esp32 2.0.17 止まりで、StackChan-BSP が要求する ESP-IDF 5.x に届かないため。

## アーキテクチャ上の要点

### ファーム側の並行性

`loop()` は顔の描画とタッチ処理だけを回し、**通信は `chatWorker` という常駐タスクが担当する**。
`loop()` の中で HTTP を待つと描画が止まり「壊れた」ように見えるため。

- **ワーカーは `setup()` で1つだけ作る。** リクエストごとに `xTaskCreate` する実装は連打で固まった。
  タスクスタックは PSRAM ではなく内蔵RAM（約512KB）から取られる。
- 両者のやり取りは `volatile` なフラグ（`requestPending` / `chatInFlight` / `speechStarted` /
  `ttsFailed` / `mouthTarget`）のみ。ロックは使っていない。
- 「1往復」は **会話 + 音声合成 + 再生の完了まで**。`chatInFlight` はその間ずっと立つ。
- `loop()` 側に `CHAT_TIMEOUT_MS`(45秒) の見張りがある。**無言で固まるのが最悪なので、
  何が起きても操作可能な状態へ戻す。** HTTP 個別のタイムアウトはこれより短くしてある。

### 音声再生

`playSpeech()` が `/tts` のレスポンスを**受信しながら再生する**（1秒48KB あり全部は載らない）。

- **`M5.Speaker.playRaw()` はコピーせずポインタを保持する。** 再生完了前に書き換えると音が壊れる。
- キューは1チャンネル2スロットなので、**バッファを3個で回す**（`AUDIO_BUFFERS = 3`）。
- 音声はチャンネル0、効果音はチャンネル1。取り合うと途切れる。
- 口パクは同じバッファの振幅から計算し、`mouthTarget` 経由で `loop()` が Avatar に渡す。
  実際に鳴っているのは1つ前のチャンクなので、**1つずらして参照している**。

### 表情

サーバーが `/chat` で `{reply, emotion}` を返す（Gemini の `responseSchema` で形を保証）。
`emotion` は Avatar の6種類 `neutral/happy/sleepy/doubt/sad/angry` に対応し、
本体側は知らない値を `Neutral` に落とす。**サーバーを直しても焼き直さずに済むようにするため。**

表情の切り替えは「返事が届いた時点」ではなく **`speechStarted`（実際に声が出た瞬間）** で行う。
音・口・表情を同じ瞬間に揃えるため。

### 吹き出し

返事の表示には**使っていない**。ステータス（「Wi-Fi探し中」「サーバーがないよ」など）と、
音声合成に失敗したときの逃がし先のみ。

- `avatar.setSpeechText()` は String にコピーするので、**変更のたびに呼び直す**。
- Balloon は折り返さない。フォントを2倍に拡大して1行で描くだけなので、
  `efontJA_16` で**全角8文字が限界**（`MAX_VISIBLE_CHARS`）。超える分はページ送り。
  ステータス文言は1ページに収めること。
- 空文字列を渡すと吹き出しごと消える。`hideSpeech()` はこれを使っている。
- 日本語を出すには `avatar.setSpeechFont(&fonts::efontJA_16)` が必須。

## 実機を触るときの注意

- **`Serial.setTxTimeoutMs(0)` を消さない。** CoreS3 の `Serial` は USB 直結の CDC で、
  PC がポートを開いていないと `printf` が返らず **`loop()` ごと固まる**。
  症状は「画面は出たままタップが効かない」で、クラッシュと見分けがつかない。
  `M5.begin()` の後に `Serial.begin()` を張り直す必要もある。
- **`[beat]` ログの `touchSeen` / `taps` を消さない。** タッチICが固着する不具合が実際に起きており、
  切り分けにこの数字が要る。`touchSeen=0` ならソフトの判定以前にパネルが何も返していない。
- **タッチが死んだらソフトリセットでは直らない。完全な電源断が要る**
  （USBを抜き、左側面ボタンを6秒長押し、10秒待って挿し直す。内蔵バッテリーがあるため）。
- **`ESP.getFreeHeap()` だけ見ても不十分。** PSRAM を含むため当てにならない。
  `heap_caps_get_free_size(MALLOC_CAP_INTERNAL)` も併せて見る。
- 自作の型に **`Face` という名前を使わない**。`m5avatar::Face` と衝突して ambiguous になる。
- **NTP は飾りではない。** HTTPS の証明書検証に時刻を使うので、狂うと
  「Wi-Fi は繋がるのに API だけ失敗する」という症状になる。
- Wi-Fi は 2.4GHz のみ（ESP32 は 5GHz 非対応）。
- サーボの Y軸（上下）は **5〜90度の範囲**で使う。角度の単位は 10 = 1度。
- ビルド末尾に出る `firmware.factory.bin` の esptool エラーは**無視してよい**
  （プラットフォームが SCons を経由せず直接 exe を呼ぶため差し替えが効かない。
  `firmware.bin` は正常に生成され、書き込みにも影響しない）。

## ドキュメントの置き場所

書き足すときは、この3つのどれかに入れる。**新しいファイルを増やさない。**

| ファイル | 入れるもの | 入れないもの |
|---|---|---|
| `CLAUDE.md` | いま守るべきルール・設計判断の理由 | 経緯、作業ログ |
| `TODO.md` | これからやること | 終わったこと（**消す**）、長い理由づけ |
| `NOTES.md` | 調べて分かったこと、実測値、切り分け手順 | 未来の予定 |

**CLAUDE.md は毎回全文がコンテキストに載るので、短く保つ。** 長い調査結果は NOTES.md に置き、
必要ならここから参照する。

`TODO.md` は人間がやりたいことを書き殴る場所なので、**1項目1行のリストのまま保つ**。
見出し・節・入れ子を増やさない。並び順がそのまま優先度（上が先）。
見積もり `[S]/[M]/[L]` は Claude Code が埋める。

終わった項目は消す。**調べたことや設計判断が出たら、消す前に NOTES.md か CLAUDE.md へ移す。**

## コミットルール
- コミット前に不要なデバッグ用ログやコメントアウト、検証用ファイル・コードが残っていないか確認すること
- TODOごとにコミットを基本とする。TODOで複数コミットになるのは許容
- コミット前にユーザーに承認を求めること