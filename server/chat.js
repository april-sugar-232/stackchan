// 人格・モデルの確認用。ターミナルから文字で話しかける。
//
//   npm run chat                  対話モード（空行か Ctrl+C で終わる）
//   npm run chat -- こんにちは     1回だけ聞いて終わる
//
// **実機もサーバーも要らない。** SYSTEM_PROMPT を書き換えたときは、
// まずこれで手応えを確かめてから実機に持っていくのが早い。

import { createInterface } from "node:readline/promises";
import { ask, resetHistory, MODEL } from "./brain.js";

async function once(text) {
  const started = Date.now();
  const { reply, emotion, game } = await ask(text);
  console.log(`スタックちゃん: ${reply}`);
  console.log(`  (${emotion} / game=${game} / ${Date.now() - started}ms)\n`);
}

// 【注意】ここで process.exit() を呼んではいけない。
// Gemini クライアントが張った接続の後始末と競合して、Windows では
// libuv のアサーション（async.c:94）で落ちる。
// 呼ばなくても、標準入力を閉じれば自然に終わる。
async function main() {
  const args = process.argv.slice(2);
  if (args.length > 0) {
    await once(args.join(" "));
    return;
  }

  console.log(`スタックちゃんと話す (モデル: ${MODEL})`);
  console.log(`空行で終了。"reset" と打つと会話を忘れます。\n`);

  const rl = createInterface({ input: process.stdin, output: process.stdout });
  try {
    for (;;) {
      // 標準入力が閉じる（Ctrl+D やパイプの終端）と question() が投げる。
      // 受け止めないと ERR_USE_AFTER_CLOSE で落ちる。
      let text;
      try {
        text = (await rl.question("あなた: ")).trim();
      } catch {
        break;
      }
      if (text === "") break;

      if (text === "reset") {
        resetHistory();
        console.log("会話を忘れました\n");
        continue;
      }

      try {
        await once(text);
      } catch (err) {
        console.error(`  エラー: ${String(err.message ?? err).slice(0, 200)}\n`);
      }
    }
  } finally {
    rl.close();
  }
}

await main();
