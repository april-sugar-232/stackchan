// スタックちゃんの頭脳。
// ESP32 から来たテキストを Gemini に投げて、返事を返すだけの小さなサーバー。
//
// 起動:  npm start        （内部で node --env-file=.env server.js）
// 確認:  curl http://localhost:3000/health

import { createServer } from "node:http";
import { GoogleGenAI } from "@google/genai";

const PORT = Number(process.env.PORT ?? 3000);
const MODEL = process.env.GEMINI_MODEL ?? "gemini-3.5-flash-lite";
const API_KEY = process.env.GEMINI_API_KEY;

// 音声合成。出力は 24kHz / 16bit / モノラルの生PCM（audio/l16）で、
// ヘッダもデコードも無いのでスタックちゃんへそのまま流せる。
const TTS_MODEL = process.env.TTS_MODEL ?? "gemini-3.1-flash-tts-preview";
const TTS_VOICE = process.env.TTS_VOICE ?? "Kore";
const TTS_SAMPLE_RATE = 24000;

// 1秒あたり48KBある。長い音声は本体のメモリを圧迫するので上限を設ける。
// 10秒ぶん = 約480KB。
const TTS_MAX_BYTES = 480000;

if (!API_KEY || API_KEY.startsWith("ここに")) {
  console.error("GEMINI_API_KEY が設定されていません。server/.env を確認してください。");
  process.exit(1);
}

const ai = new GoogleGenAI({ apiKey: API_KEY });

// スタックちゃんの人格。ここを書き換えると性格が変わる。
//
// 「短く答えて」を強く指示しているのは実装上の都合で、
// 吹き出しが1ページ全角8文字しか出せないため。長い返事はページ送りが延々続いてしまう。
const SYSTEM_PROMPT = `あなたは「スタックちゃん」という小さな卓上ロボットです。
親しみやすく、少しとぼけた可愛げのある口調で話します。

必ず守ること:
- 返事は日本語で、40文字以内。長くしない。
- 箇条書きや記号、絵文字は使わない。話し言葉だけ。
- 分からないことは素直に分からないと言う。

返事に合う表情も選んでください:
- neutral: ふつう。特に感情が動いていないとき
- happy:   うれしい、楽しい、ほめられた
- sleepy:  眠い、のんびり、気だるい
- doubt:   疑問、困惑、分からない
- sad:     悲しい、残念、申し訳ない
- angry:   怒り、不満、抗議`;

// 直近の会話を覚えておく。多すぎると毎回のトークンが増えるので上限を設ける。
const MAX_TURNS = 10;
let history = [];

// Avatar が持っている表情。これ以外を返されても本体側で解釈できない。
const EMOTIONS = ["neutral", "happy", "sleepy", "doubt", "sad", "angry"];

async function ask(userText) {
  history.push({ role: "user", parts: [{ text: userText }] });
  if (history.length > MAX_TURNS * 2) {
    history = history.slice(-MAX_TURNS * 2);
  }

  // 返事と一緒に表情も決めてもらう。
  // 別のAPI呼び出しで感情分類する案もあるが、遅延もコストも倍になるので
  // 1回の呼び出しで両方返させる。スキーマを渡せば形は保証される。
  const res = await ai.models.generateContent({
    model: MODEL,
    contents: history,
    config: {
      systemInstruction: SYSTEM_PROMPT,
      responseMimeType: "application/json",
      responseSchema: {
        type: "OBJECT",
        properties: {
          reply:   { type: "STRING", description: "スタックちゃんの返事" },
          emotion: { type: "STRING", enum: EMOTIONS, description: "返事に合う表情" },
        },
        required: ["reply", "emotion"],
      },
    },
  });

  let reply = "";
  let emotion = "neutral";
  try {
    const parsed = JSON.parse(res.text ?? "{}");
    reply = String(parsed.reply ?? "").trim();
    if (EMOTIONS.includes(parsed.emotion)) emotion = parsed.emotion;
  } catch (err) {
    // スキーマを渡しているので通常ここには来ないが、来ても会話は止めない
    console.warn("  JSONとして読めなかった:", (res.text ?? "").slice(0, 120));
    reply = (res.text ?? "").trim();
  }

  // 履歴に積むのは返事の本文だけ。JSONごと入れると、それを真似た出力を誘発する。
  history.push({ role: "model", parts: [{ text: reply }] });
  return { reply, emotion };
}

// テキストを音声(生PCM)に変換する。
async function synthesize(text) {
  const res = await ai.models.generateContent({
    model: TTS_MODEL,
    contents: [{ parts: [{ text }] }],
    config: {
      responseModalities: ["AUDIO"],
      speechConfig: {
        voiceConfig: { prebuiltVoiceConfig: { voiceName: TTS_VOICE } },
      },
    },
  });

  const parts = res.candidates?.[0]?.content?.parts ?? [];
  const audio = parts.find((p) => p.inlineData)?.inlineData;
  if (!audio?.data) {
    throw new Error("音声が返ってこなかった");
  }
  return Buffer.from(audio.data, "base64");
}

function sendJson(res, status, body) {
  const payload = JSON.stringify(body);
  res.writeHead(status, {
    "Content-Type": "application/json; charset=utf-8",
    "Content-Length": Buffer.byteLength(payload),
  });
  res.end(payload);
}

function readBody(req) {
  return new Promise((resolve, reject) => {
    const chunks = [];
    let size = 0;
    req.on("data", (c) => {
      size += c.length;
      if (size > 64 * 1024) {          // 念のため上限
        reject(new Error("body too large"));
        req.destroy();
        return;
      }
      chunks.push(c);
    });
    req.on("end", () => resolve(Buffer.concat(chunks).toString("utf8")));
    req.on("error", reject);
  });
}

const server = createServer(async (req, res) => {
  const url = new URL(req.url, `http://${req.headers.host}`);
  console.log(`${req.method} ${url.pathname}`);

  // 疎通確認用。ESP32 から繋がるかをまずこれで試す。
  if (req.method === "GET" && url.pathname === "/health") {
    return sendJson(res, 200, { ok: true, model: MODEL, turns: history.length });
  }

  // 会話履歴をリセット
  if (req.method === "POST" && url.pathname === "/reset") {
    history = [];
    console.log("履歴をリセットしました");
    return sendJson(res, 200, { ok: true });
  }

  // テキストを音声にして返す。本文は JSON ではなく生の PCM バイト列。
  if (req.method === "POST" && url.pathname === "/tts") {
    try {
      const raw = await readBody(req);
      const { text } = JSON.parse(raw || "{}");
      if (!text) return sendJson(res, 400, { error: "text がありません" });

      console.log(`  音声にする  : ${text}`);
      const started = Date.now();
      const pcm = await synthesize(text);
      const seconds = pcm.length / (TTS_SAMPLE_RATE * 2);
      console.log(
        `  できた      : ${pcm.length.toLocaleString()}バイト ` +
        `${seconds.toFixed(1)}秒  (${Date.now() - started}ms)`
      );

      if (pcm.length > TTS_MAX_BYTES) {
        console.warn(`  長すぎるので ${TTS_MAX_BYTES} バイトで切る`);
      }
      const body = pcm.subarray(0, TTS_MAX_BYTES);

      // Content-Length を必ず付ける。本体側が総量を知れると受信ループを組みやすい。
      res.writeHead(200, {
        "Content-Type": `audio/l16; rate=${TTS_SAMPLE_RATE}; channels=1`,
        "Content-Length": body.length,
      });
      return res.end(body);
    } catch (err) {
      const msg = String(err.message ?? err);

      // 無料枠のレート制限。TTS モデルは上限が低く、続けて試すと普通に当たる。
      // 少し待てば回復するので、本体側が区別できるよう 429 のまま返す。
      const isQuota = /\b429\b|RESOURCE_EXHAUSTED|quota/i.test(msg);
      if (isQuota) {
        const retry = msg.match(/"retryDelay"\s*:\s*"([^"]+)"/)?.[1] ?? "不明";
        console.warn(`  レート制限(429)。${retry} ほど待てば回復する`);
        return sendJson(res, 429, { error: "rate_limited", retryAfter: retry });
      }

      console.error("  音声合成エラー:", msg.slice(0, 300));
      return sendJson(res, 500, { error: msg.slice(0, 300) });
    }
  }

  if (req.method === "POST" && url.pathname === "/chat") {
    try {
      const raw = await readBody(req);
      const { text } = JSON.parse(raw || "{}");
      if (!text) return sendJson(res, 400, { error: "text がありません" });

      console.log(`  なんて言われた: ${text}`);
      const started = Date.now();
      const { reply, emotion } = await ask(text);
      console.log(`  なんて答えた  : ${reply}`);
      console.log(`  どんな顔で    : ${emotion}  (${Date.now() - started}ms)`);

      return sendJson(res, 200, { reply, emotion });
    } catch (err) {
      console.error("  エラー:", err.message);
      return sendJson(res, 500, { error: String(err.message) });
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
});
