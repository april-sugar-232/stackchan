// スタックちゃんの中継サーバー。
// ESP32 から来た音声を Gemini に渡し、返事と合成音声を返すだけ。
// 人格・モデル・会話そのものは brain.js にある。
//
// 起動:  npm start        （内部で node --env-file=.env server.js）
// 確認:  curl http://localhost:3000/health
// 人格を試す: npm run chat （サーバーも実機も要らない）

import { createServer } from "node:http";
import { statSync } from "node:fs";
import {
  MODEL, TTS_MODEL, TTS_VOICE, TTS_SAMPLE_RATE,
  askVoice, synthesize, resetHistory, historyLength,
} from "./brain.js";
import { startJudge, prepareClips, getClip, judgeFrames } from "./game.js";

const PORT = Number(process.env.PORT ?? 3000);

// 起動時刻と brain.js の更新時刻。**「プロンプトを直したのに反映されない」の切り分けに要る。**
const STARTED_AT = new Date();
const BRAIN_PATH = new URL("./brain.js", import.meta.url);

// 1秒あたり48KBある。長い音声は本体のメモリを圧迫するので上限を設ける。
// 10秒ぶん = 約480KB。
const TTS_MAX_BYTES = 480000;

// 話しかけられた音声の受け口。16kHz/16bit/モノラルなら1秒32KB。
// 64秒ぶん。本体の上限(30秒)に対して余裕を持たせてある。
const VOICE_MAX_BYTES = 2 * 1024 * 1024;

// あっち向いてホイの写真（320x240 の JPEG が数枚で 40KB ほど）
const PHOTO_MAX_BYTES = 512 * 1024;

function sendJson(res, status, body) {
  const payload = JSON.stringify(body);
  res.writeHead(status, {
    "Content-Type": "application/json; charset=utf-8",
    "Content-Length": Buffer.byteLength(payload),
  });
  res.end(payload);
}

// 生のバイト列をそのまま受け取る。
function readRawBody(req, maxBytes) {
  return new Promise((resolve, reject) => {
    const chunks = [];
    let size = 0;
    req.on("data", (c) => {
      size += c.length;
      if (size > maxBytes) {
        reject(new Error(`body too large (> ${maxBytes})`));
        req.destroy();
        return;
      }
      chunks.push(c);
    });
    req.on("end", () => resolve(Buffer.concat(chunks)));
    req.on("error", reject);
  });
}

function readJsonBody(req) {
  return readRawBody(req, 64 * 1024).then((buf) => buf.toString("utf8"));
}

// 音の大きさを見る。小さすぎ（平均が数百以下）や割れ（振り切れが多い）の判断に使う。
function analyzePcm(pcm) {
  const samples = Math.floor(pcm.length / 2);
  let peak = 0;
  let sum = 0;
  let clipped = 0;
  for (let i = 0; i < samples; i++) {
    const v = Math.abs(pcm.readInt16LE(i * 2));
    if (v > peak) peak = v;
    if (v > 32000) clipped++;
    sum += v;
  }
  return { samples, peak, mean: Math.round(sum / (samples || 1)), clipped };
}

const server = createServer(async (req, res) => {
  const url = new URL(req.url, `http://${req.headers.host}`);
  console.log(`${req.method} ${url.pathname}`);

  // 疎通確認用。ESP32 から繋がるかをまずこれで試す。
  if (req.method === "GET" && url.pathname === "/health") {
    const brainModifiedAt = statSync(BRAIN_PATH).mtime;
    return sendJson(res, 200, {
      ok: true,
      model: MODEL,
      turns: historyLength(),
      startedAt: STARTED_AT.toISOString(),
      brainModifiedAt: brainModifiedAt.toISOString(),
      // true なら動いているのは古い人格。再起動が要る。
      stale: brainModifiedAt > STARTED_AT,
    });
  }

  // 会話履歴をリセット
  if (req.method === "POST" && url.pathname === "/reset") {
    resetHistory();
    console.log("履歴をリセットしました");
    return sendJson(res, 200, { ok: true });
  }

  // テキストを音声にして返す。本文は JSON ではなく生の PCM バイト列。
  if (req.method === "POST" && url.pathname === "/tts") {
    try {
      const raw = await readJsonBody(req);
      const { text } = JSON.parse(raw || "{}");
      if (!text) return sendJson(res, 400, { error: "text がありません" });

      console.log(`  音声にする  : ${text}`);
      const started = Date.now();
      let sent = 0;
      let firstMs = 0;

      // できたそばから流す。総量は最後まで分からないので Content-Length は付かない。
      for await (const chunk of synthesize(text)) {
        // ヘッダは最初のチャンクが取れてから書く。
        // ここより前に失敗したときは、まだ 500 を返せる。
        if (sent === 0) {
          firstMs = Date.now() - started;
          // **chunked にしないこと。** 本体は getStreamPtr() の生のバイト列を
          // そのまま PCM として鳴らすので、チャンク長のヘッダが混じると音が壊れる。
          // Connection: close にして、接続を切ることで終わりを伝える。
          res.useChunkedEncodingByDefault = false;
          res.writeHead(200, {
            "Content-Type": `audio/l16; rate=${TTS_SAMPLE_RATE}; channels=1`,
            "Connection": "close",
          });
        }

        // 長すぎる音声は本体のメモリと待ち時間を圧迫するので、ここで打ち切る。
        const room = TTS_MAX_BYTES - sent;
        const piece = chunk.length > room ? chunk.subarray(0, room) : chunk;
        res.write(piece);
        sent += piece.length;
        if (sent >= TTS_MAX_BYTES) {
          console.warn(`  長すぎるので ${TTS_MAX_BYTES} バイトで切る`);
          break;
        }
      }

      const seconds = sent / (TTS_SAMPLE_RATE * 2);
      console.log(
        `  できた      : ${sent.toLocaleString()}バイト ` +
        `${seconds.toFixed(1)}秒  (最初の音まで ${firstMs}ms, 全部で ${Date.now() - started}ms)`
      );
      return res.end();
    } catch (err) {
      const msg = String(err.message ?? err);
      console.error("  音声合成エラー:", msg.slice(0, 300));
      // 途中で切れたときはヘッダを書き終えているので、JSON では返せない。
      // 本体側は短い音声として受け取る（受信ループが空振りを検知して抜ける）。
      if (res.headersSent) return res.end();
      return sendJson(res, 500, { error: msg.slice(0, 300) });
    }
  }

  // 音声で話しかけられたとき。本文は JSON ではなく生の PCM バイト列。
  if (req.method === "POST" && url.pathname === "/chat-voice") {
    try {
      const pcm = await readRawBody(req, VOICE_MAX_BYTES);
      const sampleRate = Number(req.headers["x-sample-rate"] ?? 16000);
      if (pcm.length < 2) return sendJson(res, 400, { error: "音声データがありません" });

      // 聞き取れないときに、マイクの問題かどうかを判断する材料としてログに出す
      const { samples, peak, mean, clipped } = analyzePcm(pcm);
      console.log(
        `  音声で受信  : ${(samples / sampleRate).toFixed(1)}秒 ${sampleRate}Hz  ` +
        `ピーク=${peak} 平均=${mean} 振り切れ=${clipped}`
      );
      if (peak < 2000) console.warn("  → 小さすぎる。マイクの増幅(magnification)を上げる");
      if (clipped > samples * 0.01) console.warn("  → 割れている。増幅を下げる");

      const started = Date.now();
      const { reply, emotion, heard, game } = await askVoice(pcm, sampleRate);
      console.log(`  なんて言われた: ${heard || "(聞き取れなかった)"}`);
      console.log(`  なんて答えた  : ${reply}`);
      console.log(`  どんな顔で    : ${emotion}  (${Date.now() - started}ms)`);
      if (game !== "none") console.log(`  遊び          : ${game}`);

      return sendJson(res, 200, { reply, emotion, heard, game });
    } catch (err) {
      const msg = String(err.message ?? err);
      console.error("  音声チャットエラー:", msg.slice(0, 300));
      return sendJson(res, 500, { error: msg.slice(0, 300) });
    }
  }

  // あっち向いてホイのセリフ。/tts と違い、全部できてから Content-Length 付きで返す。
  if (req.method === "GET" && url.pathname === "/game-voice") {
    try {
      const clip = await getClip(url.searchParams.get("id"));
      if (!clip) return sendJson(res, 404, { error: "そのセリフはありません" });
      res.writeHead(200, {
        "Content-Type": `audio/l16; rate=${TTS_SAMPLE_RATE}; channels=1`,
        "Content-Length": clip.length,
      });
      return res.end(clip);
    } catch (err) {
      const msg = String(err.message ?? err);
      console.error("  セリフのエラー:", msg.slice(0, 300));
      return sendJson(res, 500, { error: msg.slice(0, 300) });
    }
  }

  // 指の向きの判定。本文は JPEG を連結したもので、区切りは X-Frame-Sizes で受ける。
  if (req.method === "POST" && url.pathname === "/game-judge") {
    try {
      const body = await readRawBody(req, PHOTO_MAX_BYTES);
      const sizes = String(req.headers["x-frame-sizes"] ?? "").split(",").map(Number);
      if (sizes.some((n) => !(n > 0)) || sizes.reduce((a, b) => a + b, 0) !== body.length) {
        return sendJson(res, 400, { error: "X-Frame-Sizes が本文と合いません" });
      }

      let offset = 0;
      const frames = sizes.map((size) => body.subarray(offset, (offset += size)));
      const started = Date.now();
      const { dir, dirs } = await judgeFrames(frames);
      console.log(`  指の向き      : ${dir}  [${dirs.join(" ")}] (${Date.now() - started}ms)`);
      return sendJson(res, 200, { dir });
    } catch (err) {
      const msg = String(err.message ?? err);
      console.error("  判定エラー:", msg.slice(0, 300));
      return sendJson(res, 500, { error: msg.slice(0, 300) });
    }
  }

  sendJson(res, 404, { error: "not found" });
});

// 0.0.0.0 で待ち受ける。localhost だけだとスタックちゃんから繋がらない。
server.listen(PORT, "0.0.0.0", () => {
  console.log(`スタックちゃんサーバー起動`);
  console.log(`  会話   : ${MODEL}`);
  console.log(`  音声   : ${TTS_MODEL} / 声=${TTS_VOICE}`);
  console.log(`  ポート : ${PORT}`);
  console.log(`  疎通   : curl http://localhost:${PORT}/health`);
  startJudge();
  prepareClips();
});
