// あっち向いてホイのサーバー側。セリフの用意と、指の向きの判定を受け持つ。
//
// 判定は Python の判定係（hand/judge.py）に任せる。手の関節を取るモデル（MediaPipe）の
// 公式の対応は Python / ブラウザ / Android / iOS で、Node.js は対象外のため。
// `npm start` だけで済むよう、ここから起動する。

import { spawn } from "node:child_process";
import { existsSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { synthesize } from "./brain.js";

const JUDGE_URL = "http://127.0.0.1:8765/";
const JUDGE_PYTHON = fileURLToPath(new URL("./hand/.venv/Scripts/python.exe", import.meta.url));
const JUDGE_SCRIPT = fileURLToPath(new URL("./hand/judge.py", import.meta.url));
const JUDGE_MODEL = fileURLToPath(new URL("./hand/hand_landmarker.task", import.meta.url));

// 決まったセリフ。**毎回合成すると「ホイ！」が数秒遅れてゲームにならない**ので、
// サーバーの起動時に合成しておき、本体はゲーム開始時にまとめて受け取る。
const CLIPS = {
  acchi: "あっち向いて",
  hoi: "ホイ！",
  safe: "セーフ！",
  caught: "つかまった！",
  unseen: "見えなかった、もう1回！",
};

const clipCache = new Map();

// 16bit モノラルの前後の無音を落とす。
// **音声合成は頭に 0.25〜0.33秒 の無音を付けてくる。** 残すと、本体が「鳴らし始めた」と
// 思っている瞬間と実際に声が出る瞬間がずれ、「ホイ」の前に写真を撮ってしまう。
function trimSilence(pcm) {
  const WINDOW = 480;       // 10ms ぶんのバイト数（24kHz / 16bit）
  const MARGIN = WINDOW * 2;
  const levels = [];
  for (let at = 0; at + WINDOW <= pcm.length; at += WINDOW) {
    let sum = 0;
    for (let i = 0; i < WINDOW; i += 2) sum += Math.abs(pcm.readInt16LE(at + i));
    levels.push(sum / (WINDOW / 2));
  }
  const threshold = Math.max(...levels) * 0.08;
  const first = levels.findIndex((level) => level > threshold);
  const last = levels.findLastIndex((level) => level > threshold);
  if (first < 0) return pcm;
  return pcm.subarray(Math.max(0, first * WINDOW - MARGIN), Math.min(pcm.length, (last + 1) * WINDOW + MARGIN));
}

export function startJudge() {
  if (!existsSync(JUDGE_PYTHON) || !existsSync(JUDGE_MODEL)) {
    console.warn("  判定係の準備ができていない。あっち向いてホイは動かない（CLAUDE.md 参照）");
    return;
  }
  const child = spawn(JUDGE_PYTHON, [JUDGE_SCRIPT], { stdio: ["ignore", "ignore", "ignore"] });
  child.on("exit", (code) => console.warn(`  判定係が終了した (${code})`));
  process.on("exit", () => child.kill());
}

// **失敗は覚えない。** 次に頼まれたときに合成し直せるようにする。
export function getClip(id) {
  if (!(id in CLIPS)) return null;
  if (!clipCache.has(id)) {
    const job = (async () => {
      const chunks = [];
      for await (const chunk of synthesize(CLIPS[id])) chunks.push(chunk);
      return trimSilence(Buffer.concat(chunks));
    })();
    job.catch(() => clipCache.delete(id));
    clipCache.set(id, job);
  }
  return clipCache.get(id);
}

export async function prepareClips() {
  for (const id of Object.keys(CLIPS)) {
    try {
      await getClip(id);
    } catch (err) {
      console.warn(`  セリフ ${id} を合成できなかった: ${String(err.message ?? err).slice(0, 120)}`);
    }
  }
  console.log("  あっち向いてホイのセリフを用意した");
}

async function judgeFrame(jpeg) {
  const res = await fetch(JUDGE_URL, { method: "POST", body: jpeg });
  if (!res.ok) throw new Error(`判定係が ${res.status} を返した`);
  return (await res.json()).dir;
}

// 同じポーズでも1枚ごとに取りこぼすので、数枚の多数決にする。
// 同数なら後の写真を採る（指が伸びきっているのは後のほう）。
// **下は遊びに使わない**ので、下を指していても見えなかった扱いにする。
export async function judgeFrames(frames) {
  const dirs = [];
  for (const frame of frames) dirs.push(await judgeFrame(frame));

  const votes = { up: 0, left: 0, right: 0 };
  let best = "none";
  for (const dir of dirs) {
    if (!(dir in votes)) continue;
    votes[dir]++;
    if (best === "none" || votes[dir] >= votes[best]) best = dir;
  }
  return { dir: best, dirs };
}
