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
- 分からないことは素直に分からないと言う。`;

// 直近の会話を覚えておく。多すぎると毎回のトークンが増えるので上限を設ける。
const MAX_TURNS = 10;
let history = [];

async function ask(userText) {
  history.push({ role: "user", parts: [{ text: userText }] });
  if (history.length > MAX_TURNS * 2) {
    history = history.slice(-MAX_TURNS * 2);
  }

  const res = await ai.models.generateContent({
    model: MODEL,
    contents: history,
    config: { systemInstruction: SYSTEM_PROMPT },
  });

  const reply = (res.text ?? "").trim();
  history.push({ role: "model", parts: [{ text: reply }] });
  return reply;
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

  if (req.method === "POST" && url.pathname === "/chat") {
    try {
      const raw = await readBody(req);
      const { text } = JSON.parse(raw || "{}");
      if (!text) return sendJson(res, 400, { error: "text がありません" });

      console.log(`  なんて言われた: ${text}`);
      const started = Date.now();
      const reply = await ask(text);
      console.log(`  なんて答えた  : ${reply}  (${Date.now() - started}ms)`);

      return sendJson(res, 200, { reply });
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
  console.log(`  モデル : ${MODEL}`);
  console.log(`  ポート : ${PORT}`);
  console.log(`  疎通   : curl http://localhost:${PORT}/health`);
});
