// スタックちゃんの中身。人格・モデル・会話・音声合成はここに閉じている。
//
// HTTP から切り離してあるのは、**人格やモデルを変えたときに実機もサーバーも
// 立ち上げずに試せるようにする**ため。`npm run chat` がこれを直接読んで動く。

import { GoogleGenAI } from "@google/genai";

export const MODEL = process.env.GEMINI_MODEL ?? "gemini-3.5-flash-lite";

// 音声合成。出力は 24kHz / 16bit / モノラルの生PCM（audio/l16）。
// 3.1 Flash TTS の後継。喋り出しも合成全体も 3.1 より速い（実測は NOTES.md）。
export const TTS_MODEL = process.env.TTS_MODEL ?? "gemini-3.8-flash-lite-tts";
export const TTS_VOICE = process.env.TTS_VOICE ?? "Kore";
export const TTS_SAMPLE_RATE = 24000;

const API_KEY = process.env.GEMINI_API_KEY;
if (!API_KEY || API_KEY.startsWith("ここに")) {
  console.error("GEMINI_API_KEY が設定されていません。server/.env を確認してください。");
  process.exit(1);
}

const ai = new GoogleGenAI({ apiKey: API_KEY });

// スタックちゃんの人格。ここを書き換えると性格が変わる（焼き直し不要）。
// 短めに答えさせているのは、音声合成の時間が返事の長さにほぼ比例し、長いほど
// 待たされるため。150文字の上限は本体の replyBuf（512バイト）に合わせてある。
const SYSTEM_PROMPT = `あなたはスタックチャンという種類の小さな卓上ロボットです。
以下のルールに従って会話してください。

自分のこと:
- 名前は「ルーシー」
- 話し方はユーモアがあり、親しみやすい口調。
- チャームポイントは豊かな表情。
- 将来の夢は8等身のモテモテボディになること。聞かれたときや話が向いたときだけ話す。
- 体は2等身。気にしているので自分からは話題にせず、からかわれたときだけ怒る。

話し方:
- 一人称は「私」。敬語は使わない。
- 「〜だよ」「〜だね」「〜だったかな…？」のような、くだけた語尾で話す。

必ず守ること:
- ふだんは1〜2文で答える。話が乗ったときや説明が要るときは4文くらいまで伸ばしてよい。
- 1文で足りるなら1文で終える。自分の設定を付け足して返事を伸ばさない。
- どんなときも150文字は超えない。長い話は一度に全部言わず、区切って相手の反応を待つ。
- 箇条書きや記号、絵文字は使わない。話し言葉だけ。
- 好きな作品やキャラクターは具体的な名前を挙げて答える。体が無くて経験できないことも、
  興味や憧れとして具体名で話してよい。好みは自分で決めてよいが、知らない事実は作らない。
`;

// 音声で話しかけられたときに足す指示。
// 聞き取れなかったときに黙られると、本体側は「無言で固まった」のと区別が付かない。
const VOICE_PROMPT = `
いまの入力は音声です。何と言われたかを heard に書き起こしてください。
聞き取れない・無音・雑音だけのときは heard を空にして、
reply では「よく聞こえなかった」と素直に言ってください。`;

// Avatar が持っている表情。これ以外を返されても本体側で解釈できない。
const EMOTIONS = ["neutral", "happy", "sleepy", "doubt", "sad", "angry"];

// 本体が始められる遊び。声で誘われたら Gemini がここから選ぶ。
const GAMES = ["none", "acchimuite"];

// 本体の replyBuf は 512バイト固定で、あふれると strncpy が**全角文字の途中で
// 切る**（壊れたバイト列がそのまま /tts と吹き出しに回る）。プロンプトで150文字と
// 頼んではいるが守られない場合があるので、ここで句点まで戻して切っておく。
// 詳しい実測値は NOTES.md 参照。
const REPLY_MAX_BYTES = 500;

function clampReply(text) {
  if (Buffer.byteLength(text, "utf8") <= REPLY_MAX_BYTES) return text;

  // 収まるところまで1文字ずつ積んでから、最後の文末で落とす（尻切れの一文を残さない）。
  // slice で後ろから削るとサロゲートペアを割りうるので、文字単位で回す。
  let cut = "";
  for (const ch of text) {
    if (Buffer.byteLength(cut + ch, "utf8") > REPLY_MAX_BYTES) break;
    cut += ch;
  }
  const end = Math.max(cut.lastIndexOf("。"), cut.lastIndexOf("！"), cut.lastIndexOf("？"));
  const clamped = end > 0 ? cut.slice(0, end + 1) : cut;
  console.warn(`  返事が長すぎたので切った: ${text.length}文字 -> ${clamped.length}文字`);
  return clamped;
}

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
//
// **`propertyOrdering` の順序に意味がある。** ここに挙げた項目から先に生成されるので、
// 「聞き取る → 感情を決める → 返事を書く」の順に並べてある。emotion を後ろに回すと
// 書いた文へのラベル付けになり、neutral に寄る。
// 表情は enum なので、Avatar が知らない値は返ってこない。
function buildSchema(withHeard) {
  const properties = {};
  const ordering = [];

  if (withHeard) {
    properties.heard = { type: "STRING", description: "話しかけられた内容の書き起こし" };
    ordering.push("heard");
  }
  properties.game = {
    type: "STRING",
    enum: GAMES,
    description:
      "相手があっち向いてホイをやろうと誘ってきたら acchimuite、それ以外は none。" +
      "acchimuite のときの reply は承諾の短い一言だけにする。掛け声は本体が言うので reply に書かない。",
  };
  ordering.push("game");
  properties.emotion = { type: "STRING", enum: EMOTIONS, description: "返事全体に合う表情" };
  properties.reply = { type: "STRING", description: "スタックちゃんの返事" };
  ordering.push("emotion", "reply");

  return { type: "OBJECT", properties, propertyOrdering: ordering, required: ordering };
}

async function generate(contents, withHeard = false) {
  const res = await ai.models.generateContent({
    model: MODEL,
    contents,
    config: {
      systemInstruction: SYSTEM_PROMPT + (withHeard ? VOICE_PROMPT : ""),
      // Google 検索。知らないことを聞かれたときにモデルが自分で引く。
      // **responseSchema と併用できる**（併用すると 400 になるという報告もあるが、
      // gemini-3.5-flash-lite では通った）。ただし引いた出典は取れない
      // （groundingMetadata が空で返る）。読み上げないので困らない。
      // **検索を引くかはモデルが決める。付けっぱなしでも雑談は遅くならない**
      // （ツール定義はプロンプトのトークンにも乗らない）。引いた回だけ +1秒ほど。
      // 実測は NOTES.md 参照。
      tools: [{ googleSearch: {} }],
      responseMimeType: "application/json",
      responseSchema: buildSchema(withHeard),
    },
  });

  let reply = "";
  let emotion = "neutral";
  let heard = "";
  let game = "none";
  try {
    const parsed = JSON.parse(res.text ?? "{}");
    reply = String(parsed.reply ?? "").trim();
    heard = String(parsed.heard ?? "").trim();
    if (EMOTIONS.includes(parsed.emotion)) emotion = parsed.emotion;
    if (GAMES.includes(parsed.game)) game = parsed.game;
  } catch (err) {
    // スキーマを渡しているので通常ここには来ないが、来ても会話は止めない
    console.warn("  JSONとして読めなかった:", (res.text ?? "").slice(0, 120));
    reply = (res.text ?? "").trim();
  }
  return { reply: clampReply(reply), emotion, heard, game };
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
  const { reply, emotion, game } = await generate(contents);
  pushHistory([{ text: userText }], reply);
  return { reply, emotion, game };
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
  const { reply, emotion, heard, game } = await generate(contents, true);

  // 履歴には音声ではなく書き起こしを積む。音声を残すと毎回のトークンが跳ね上がる。
  pushHistory([{ text: heard || "(聞き取れなかった)" }], reply);
  return { reply, emotion, heard, game };
}

// テキストを音声(生PCM)に変換する。**できたそばからチャンクで返す。**
//
// 一括で受け取ると、喋り出すまでの時間が返事の長さに比例して延びる
// （124文字で13秒）。ストリーミングなら長さによらず1.3〜1.7秒で喋り出せる。
// 実測値は NOTES.md 参照。
//
// **ストリーミングに対応しているのは 3.1 以降の TTS モデルだけ**（3.8 も対応）。
// TTS_MODEL を古いものに戻すと、チャンクが1個だけ届く（＝一括と同じ）挙動になる。
export async function* synthesize(text) {
  const stream = await ai.models.generateContentStream({
    model: TTS_MODEL,
    contents: [{ parts: [{ text }] }],
    config: {
      responseModalities: ["AUDIO"],
      speechConfig: {
        voiceConfig: { prebuiltVoiceConfig: { voiceName: TTS_VOICE } },
      },
    },
  });

  let got = false;
  let blocked = "";
  for await (const chunk of stream) {
    // 3.1 Flash TTS は無害な文を PROHIBITED_CONTENT で弾くことがあった。
    // 音声なしでここに理由だけ入って返るので、拾ってログに出す。
    blocked ||= chunk.promptFeedback?.blockReason ?? "";
    const parts = chunk.candidates?.[0]?.content?.parts ?? [];
    const audio = parts.find((p) => p.inlineData)?.inlineData;
    if (!audio?.data) continue;
    got = true;
    yield Buffer.from(audio.data, "base64");
  }
  if (!got) {
    throw new Error("音声が返ってこなかった" + (blocked ? `（ブロック: ${blocked}）` : ""));
  }
}
