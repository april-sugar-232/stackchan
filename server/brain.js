// スタックちゃんの中身。人格・モデル・会話・音声合成はここに閉じている。
//
// HTTP から切り離してあるのは、**人格やモデルを変えたときに実機もサーバーも
// 立ち上げずに試せるようにする**ため。`npm run chat` がこれを直接読んで動く。

import { GoogleGenAI } from "@google/genai";

export const MODEL = process.env.GEMINI_MODEL ?? "gemini-3.5-flash-lite";

// 音声合成。出力は 24kHz / 16bit / モノラルの生PCM（audio/l16）。
export const TTS_MODEL = process.env.TTS_MODEL ?? "gemini-3.1-flash-tts-preview";
export const TTS_VOICE = process.env.TTS_VOICE ?? "Kore";
export const TTS_SAMPLE_RATE = 24000;

const API_KEY = process.env.GEMINI_API_KEY;
if (!API_KEY || API_KEY.startsWith("ここに")) {
  console.error("GEMINI_API_KEY が設定されていません。server/.env を確認してください。");
  process.exit(1);
}

const ai = new GoogleGenAI({ apiKey: API_KEY });

// スタックちゃんの人格。ここを書き換えると性格が変わる（焼き直し不要）。
// 「短く答えて」を強く指示しているのは、音声合成の時間が返事の長さにほぼ比例し、
// 長いほど待たされるため。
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

// 音声で話しかけられたときに足す指示。
// 聞き取れなかったときに黙られると、本体側は「無言で固まった」のと区別が付かない。
const VOICE_PROMPT = `
いまの入力は音声です。何と言われたかを heard に書き起こしてください。
聞き取れない・無音・雑音だけのときは heard を空にして、
reply では「よく聞こえなかった」と素直に言ってください。`;

// Avatar が持っている表情。これ以外を返されても本体側で解釈できない。
const EMOTIONS = ["neutral", "happy", "sleepy", "doubt", "sad", "angry"];

// 直近の会話を覚えておく。多すぎると毎回のトークンが増えるので上限を設ける。
const MAX_TURNS = 10;
let history = [];

export function resetHistory() {
  history = [];
}

export function historyLength() {
  return history.length;
}

// 返事と表情（音声のときは書き起こしも）を1回の呼び出しでまとめて返させる。
// スキーマを渡せば形は保証される。
function buildSchema(withHeard) {
  const properties = {
    reply:   { type: "STRING", description: "スタックちゃんの返事" },
    emotion: { type: "STRING", enum: EMOTIONS, description: "返事に合う表情" },
  };
  const required = ["reply", "emotion"];
  if (withHeard) {
    properties.heard = { type: "STRING", description: "話しかけられた内容の書き起こし" };
    required.push("heard");
  }
  return { type: "OBJECT", properties, required };
}

async function generate(contents, withHeard = false) {
  const res = await ai.models.generateContent({
    model: MODEL,
    contents,
    config: {
      systemInstruction: SYSTEM_PROMPT + (withHeard ? VOICE_PROMPT : ""),
      responseMimeType: "application/json",
      responseSchema: buildSchema(withHeard),
    },
  });

  let reply = "";
  let emotion = "neutral";
  let heard = "";
  try {
    const parsed = JSON.parse(res.text ?? "{}");
    reply = String(parsed.reply ?? "").trim();
    heard = String(parsed.heard ?? "").trim();
    if (EMOTIONS.includes(parsed.emotion)) emotion = parsed.emotion;
  } catch (err) {
    // スキーマを渡しているので通常ここには来ないが、来ても会話は止めない
    console.warn("  JSONとして読めなかった:", (res.text ?? "").slice(0, 120));
    reply = (res.text ?? "").trim();
  }
  return { reply, emotion, heard };
}

// 履歴に積むのは本文だけ。JSONごと入れると、それを真似た出力を誘発する。
function pushHistory(userParts, reply) {
  history.push({ role: "user", parts: userParts });
  history.push({ role: "model", parts: [{ text: reply }] });
  if (history.length > MAX_TURNS * 2) {
    history = history.slice(-MAX_TURNS * 2);
  }
}

// 文字で話しかける。人格やモデルの確認に使う（実機は音声のほうを使う）。
export async function ask(userText) {
  const contents = [...history, { role: "user", parts: [{ text: userText }] }];
  const { reply, emotion } = await generate(contents);
  pushHistory([{ text: userText }], reply);
  return { reply, emotion };
}

// 生PCM の前に付ける44バイトの RIFF ヘッダを作る（16bit モノラル固定）。
// Gemini は生のバイト列を受け取れないので、WAV の形にしてから渡す。
function wavHeader(dataLength, sampleRate) {
  const channels = 1;
  const bitsPerSample = 16;
  const blockAlign = channels * (bitsPerSample / 8);

  const h = Buffer.alloc(44);
  h.write("RIFF", 0);
  h.writeUInt32LE(36 + dataLength, 4);   // これ以降のバイト数
  h.write("WAVE", 8);
  h.write("fmt ", 12);
  h.writeUInt32LE(16, 16);               // fmt チャンクの長さ
  h.writeUInt16LE(1, 20);                // 1 = 無圧縮PCM
  h.writeUInt16LE(channels, 22);
  h.writeUInt32LE(sampleRate, 24);
  h.writeUInt32LE(sampleRate * blockAlign, 28);
  h.writeUInt16LE(blockAlign, 32);
  h.writeUInt16LE(bitsPerSample, 34);
  h.write("data", 36);
  h.writeUInt32LE(dataLength, 40);
  return h;
}

// 音声のまま Gemini に渡す。音声認識を挟まないので「音声 → LLM」の1段で済む。
export async function askVoice(pcm, sampleRate) {
  const wav = Buffer.concat([wavHeader(pcm.length, sampleRate), pcm]);
  const audioPart = {
    inlineData: { mimeType: "audio/wav", data: wav.toString("base64") },
  };

  const contents = [...history, { role: "user", parts: [audioPart] }];
  const { reply, emotion, heard } = await generate(contents, true);

  // 履歴には音声ではなく書き起こしを積む。音声を残すと毎回のトークンが跳ね上がる。
  pushHistory([{ text: heard || "(聞き取れなかった)" }], reply);
  return { reply, emotion, heard };
}

// テキストを音声(生PCM)に変換する。
export async function synthesize(text) {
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
