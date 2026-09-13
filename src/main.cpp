// スタックちゃん / M5Stack CoreS3
// 画面をタップすると、サーバー経由で Gemini に話しかけて返事を吹き出しに出す。

#include <M5Unified.h>
#include <Avatar.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <string.h>

#include "secrets.h"   // WIFI_SSID / WIFI_PASSWORD / SERVER_URL。Gitには上げない

using namespace m5avatar;

Avatar avatar;

// ---- しゃべり演出 -----------------------------------------------------------
// Avatar::setSpeechText() は String にコピーする（ポインタは保持しない）。
// なので中身を書き換えただけでは画面に反映されず、変更のたびに呼び直す必要がある。
char speechBuf[128];

char fullTextBuf[512];       // 表示したい全文をここに持つ
int byteIndex    = 0;        // fullTextBuf のどこまで読んだか（バイト位置）
int bufLen       = 0;        // speechBuf に今入っているバイト数
int visibleChars = 0;        // 今のページに出ている文字数

uint32_t lastTypeMs = 0;     // 最後に1文字進めた時刻
uint32_t pageDoneMs = 0;     // ページが埋まった時刻
bool pageWaiting    = false; // ページ送り待ちか

const uint32_t TYPE_INTERVAL_MS = 90;   // 1文字あたりの間隔。小さいほど早口
const uint32_t PAGE_PAUSE_MS    = 700;  // ページが埋まってから切り替えるまでの間

// Balloon は折り返さず、フォントを2倍に拡大して1行で描く。
// 画面からはみ出さない幅は約285pxで、efontJA_16(2倍=32px/字) だと全角8文字が限界。
const int MAX_VISIBLE_CHARS = 8;

// UTF-8 の先頭バイトから、その文字が何バイトで構成されるかを返す。
int utf8CharLen(unsigned char c) {
  if (c < 0x80)           return 1;  // ASCII
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;  // ひらがな・漢字はここ
  if ((c & 0xF8) == 0xF0) return 4;  // 絵文字など
  return 1;                          // 壊れたバイトは1つ進めて逃げる
}

void clearPage() {
  memset(speechBuf, 0, sizeof(speechBuf));
  bufLen = 0;
  visibleChars = 0;
  avatar.setSpeechText(speechBuf);
}

void startSpeech(const char* text) {
  strncpy(fullTextBuf, text, sizeof(fullTextBuf) - 1);
  fullTextBuf[sizeof(fullTextBuf) - 1] = '\0';
  byteIndex = 0;
  pageWaiting = false;
  clearPage();
  lastTypeMs = millis();
}

// loop() から毎回呼ぶ。時間が来ていれば1文字ぶん進める。
void updateSpeech() {
  if (fullTextBuf[byteIndex] == '\0') return;   // もう出しきった

  // millis() は約49日でゼロに戻るが、符号なしの引き算なので
  // その瞬間をまたいでも正しく「経過時間」が求まる。組み込みの定番の書き方。
  if (pageWaiting) {
    if (millis() - pageDoneMs < PAGE_PAUSE_MS) return;
    pageWaiting = false;
    clearPage();
    lastTypeMs = millis();
    return;
  }

  if (millis() - lastTypeMs < TYPE_INTERVAL_MS) return;
  lastTypeMs = millis();

  int len = utf8CharLen((unsigned char)fullTextBuf[byteIndex]);
  if (bufLen + len >= (int)sizeof(speechBuf)) return;

  memcpy(speechBuf + bufLen, fullTextBuf + byteIndex, len);
  bufLen    += len;
  byteIndex += len;
  visibleChars++;

  avatar.setSpeechText(speechBuf);  // コピーされるので毎回渡し直す

  if (visibleChars >= MAX_VISIBLE_CHARS && fullTextBuf[byteIndex] != '\0') {
    pageWaiting = true;
    pageDoneMs = millis();
  }
}

// ---- ネットワーク ------------------------------------------------------------

bool connectWiFi(uint32_t timeoutMs) {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    updateSpeech();   // 待機中も吹き出しを進める
    delay(50);
  }
  return WiFi.status() == WL_CONNECTED;
}

// NTP で時刻を合わせる。ESP32 には電池式の時計が無いので起動のたびに取り直す。
// HTTPS の証明書検証に時刻を使うため、狂っていると後で API が失敗する。
bool syncTime(uint32_t timeoutMs) {
  configTime(9 * 3600, 0, "ntp.nict.jp", "pool.ntp.org");  // JST(+9時間)

  struct tm t;
  uint32_t start = millis();
  while (millis() - start < timeoutMs) {
    if (getLocalTime(&t, 100)) return true;
    updateSpeech();
    delay(50);
  }
  return false;
}

// ---- サーバーとの会話 --------------------------------------------------------
//
// HTTP は応答まで1〜2秒かかる。loop() の中で待つと顔の描画も止まり、
// 「固まった＝壊れた」ように見える。なので別タスクに投げて loop() は回し続ける。

char replyBuf[512];
volatile bool replyReady   = false;  // 返事が届いた
volatile bool replyFailed  = false;  // 通信に失敗した
volatile bool chatInFlight = false;  // いま問い合わせ中

char pendingPrompt[256];             // ワーカーに渡す質問文
volatile bool requestPending = false;  // ワーカーへの「投げてくれ」の合図
uint32_t chatStartedMs = 0;            // 問い合わせを始めた時刻（ハング検知用）

const uint32_t CHAT_TIMEOUT_MS = 25000;

// 実際に HTTP を投げる部分
void doChat() {
  // 15秒。loop() 側の見張り(25秒)より短くしておくこと。
  // こちらが先に諦めれば「サーバーにつながらない」と原因が分かる形で失敗できる。
  // 逆だと常に「返事がこなかった」になり、何が起きたか分からなくなる。
  uint32_t t0 = millis();
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(15000);
  http.begin(String(SERVER_URL) + "/chat");
  http.addHeader("Content-Type", "application/json");

  JsonDocument reqDoc;
  reqDoc["text"] = pendingPrompt;
  String body;
  serializeJson(reqDoc, body);

  int code = http.POST(body);
  Serial.printf("[chat] POST -> %d (%lums, rssi=%d)\n",
                code, (unsigned long)(millis() - t0), WiFi.RSSI());

  if (code == 200) {
    String payload = http.getString();
    JsonDocument resDoc;
    DeserializationError err = deserializeJson(resDoc, payload);
    if (err) {
      Serial.printf("[chat] json error: %s\n", err.c_str());
      replyFailed = true;
    } else {
      const char* reply = resDoc["reply"] | "";
      strncpy(replyBuf, reply, sizeof(replyBuf) - 1);
      replyBuf[sizeof(replyBuf) - 1] = '\0';
      Serial.printf("[chat] reply: %s\n", replyBuf);
      replyReady = true;
    }
  } else {
    Serial.printf("[chat] http failed: %s\n", http.errorToString(code).c_str());
    replyFailed = true;
  }

  http.end();
  chatInFlight = false;
}

// 常駐ワーカー。起動時に1つだけ作り、仕事が来るのを待ち続ける。
//
// 以前はタップのたびに xTaskCreate していたが、それだと連打で内蔵RAMが枯れ、
// 作成に失敗したまま chatInFlight が立ちっぱなしになって固まった。
// タスクスタックは PSRAM ではなく内蔵RAM(512KB)から取られる点に注意。
// 組み込みでは「実行時に確保せず、起動時に1回だけ確保する」のが基本。
void chatWorker(void* param) {
  for (;;) {
    if (requestPending) {
      requestPending = false;
      doChat();
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void askServer(const char* prompt) {
  if (chatInFlight) return;

  strncpy(pendingPrompt, prompt, sizeof(pendingPrompt) - 1);
  pendingPrompt[sizeof(pendingPrompt) - 1] = '\0';

  replyReady = false;
  replyFailed = false;
  chatStartedMs = millis();
  chatInFlight = true;
  requestPending = true;      // これを最後に立てる。ワーカーが走り出す合図
  Serial.printf("[chat] ask: %s\n", pendingPrompt);
}

// ---- 本体 -------------------------------------------------------------------

// タップするたびにこの順で話しかける。好きに書き換えてよい。
const char* prompts[] = {
  "こんにちは",
  "今日の気分はどう？",
  "きみの名前は？",
  "なにか面白い話をして",
  "ちょっと疲れたよ",
};
const int promptCount = sizeof(prompts) / sizeof(prompts[0]);
int promptIndex = 0;

void setup() {
  auto cfg = M5.config();
  cfg.internal_spk = true;       // 内蔵スピーカーを使う（タッチ不調とは無関係と確認済み）
  M5.begin(cfg);                 // CoreS3 を自動判別して画面・タッチ・電源を初期化

  // 音量は 0-255。うるさければ下げる。
  M5.Speaker.setVolume(80);

  // M5Unified がタッチデバイスを認識できているか。
  // 0 なら初期化の時点で失敗している＝ソフトの判定以前の問題。
  Serial.printf("[touch] enabled=%d\n", (int)M5.Touch.isEnabled());

  // M5.begin() の後に張り直す。CoreS3 の Serial は USB 直結の CDC で、
  // PC 側がポートを開いていないと write がブロックして本体が固まることがある。
  // TxTimeout を 0 にすると「聞いてる人がいなければ捨てる」動作になり、止まらない。
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);

  M5.Display.setBrightness(120); // 0-255。まぶしければ下げる

  avatar.init();                 // 顔の描画が別スレッドで走り出す
  avatar.setSpeechFont(&fonts::efontJA_16);   // 既定フォントには日本語の字形が無い

  startSpeech("Wi-Fi探し中");

  if (connectWiFi(20000)) {
    Serial.printf("[wifi] connected. ip=%s rssi=%d\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
    syncTime(10000);
    avatar.setExpression(Expression::Happy);
    startSpeech("つながったよ。画面をさわってね");

    // 起動チャイム。ここで音が出れば、スピーカーのハードは正常と確定できる。
    // tone(周波数Hz, 長さms) は鳴らし終わるのを待たずに戻るので、
    // 続けて鳴らすには少し間を空ける必要がある。
    Serial.printf("[spk] enabled=%d volume=%d\n",
                  (int)M5.Speaker.isEnabled(), M5.Speaker.getVolume());
    M5.Speaker.tone(784, 120);   // ソ
    delay(140);
    M5.Speaker.tone(988, 120);   // シ
    delay(140);
    M5.Speaker.tone(1319, 200);  // ミ（1オクターブ上）
  } else {
    avatar.setExpression(Expression::Sad);
    startSpeech("Wi-Fiダメだった");
    Serial.printf("[wifi] failed. status=%d\n", WiFi.status());
  }

  // 通信用ワーカーを1つだけ立てる。スタック 8192 は HTTPClient に必要な目安。
  // 戻り値を必ず見ること。失敗に気づかないと、以後ずっと無言で固まる。
  BaseType_t ok = xTaskCreate(chatWorker, "chat", 8192, nullptr, 1, nullptr);
  if (ok != pdPASS) {
    Serial.println("[boot] chatWorker の作成に失敗");
    avatar.setExpression(Expression::Sad);
    startSpeech("準備に失敗した");
  }

  Serial.println("[boot] ready. tap the screen.");
}

// タッチが拾えているかを数える。消さないこと。
// タッチICが固まる不具合が実際に起きており、その切り分けにこの数字が要る。
// touchSeen  : 指が触れているのをハードが見ている回数（ソフトの判定以前の話）
// tapEvents  : 「押された瞬間」として認識された回数
// touchSeen=0 のままならパネルが何も返していない → 完全な電源断で復旧する
uint32_t touchSeen = 0;
uint32_t tapEvents = 0;

void loop() {
  M5.update();                   // ボタン・タッチの状態を読み直す。毎回必要

  updateSpeech();                // セリフを少しずつ進める

  auto touch = M5.Touch.getDetail();
  if (touch.isPressed()) touchSeen++;
  if (touch.wasPressed()) tapEvents++;

  // 画面をタップしたら次の質問を投げる。
  if (touch.wasPressed()) {
    if (WiFi.status() != WL_CONNECTED) {
      // 起動直後など、まだ繋がっていないうちに触られた場合。
      // ここで弾かないと「返事がこなかった」と出て、原因が分かりにくい。
      Serial.println("[touch] Wi-Fi未接続なので無視");
      M5.Speaker.tone(220, 150);   // 低い音で「まだだよ」
      avatar.setExpression(Expression::Sleepy);
      startSpeech("まだつながってないよ");
    } else if (chatInFlight) {
      Serial.println("[touch] 返事待ちなので無視");   // 連打しても API は飛ばない
    } else {
      M5.Speaker.tone(1047, 60);   // タップの手応え
      avatar.setExpression(Expression::Doubt);
      startSpeech("んーと");
      askServer(prompts[promptIndex]);
      promptIndex = (promptIndex + 1) % promptCount;
    }
  }

  // 保険。万一ワーカーが返ってこなくても、ここで必ず操作可能な状態に戻す。
  // 無言で固まるのが一番たちが悪いので、原因が何であれ復帰できるようにしておく。
  if (chatInFlight && millis() - chatStartedMs > CHAT_TIMEOUT_MS) {
    Serial.println("[chat] タイムアウト。強制的に復帰する");
    chatInFlight = false;
    requestPending = false;
    avatar.setExpression(Expression::Sad);
    startSpeech("返事がこなかった");
  }

  // 別タスクが返事を持ち帰ったら表示する
  if (replyReady) {
    replyReady = false;
    M5.Speaker.tone(1568, 80);   // 返事が来た合図
    avatar.setExpression(Expression::Happy);
    startSpeech(replyBuf);
  }
  if (replyFailed) {
    replyFailed = false;
    avatar.setExpression(Expression::Sad);
    startSpeech("サーバーにつながらない");
  }

  // CoreS3 は起動直後のログを取りこぼすので、定期的に状態を出しておく。
  static uint32_t lastBeatMs = 0;
  if (millis() - lastBeatMs > 5000) {
    lastBeatMs = millis();
    // getFreeHeap() は PSRAM を含むので当てにならない。
    // タスクスタックは内蔵RAMからしか取れないので、そちらを分けて見る。
    Serial.printf("[beat] wifi=%d rssi=%d internal=%u touchSeen=%lu taps=%lu inflight=%d\n",
                  WiFi.status(), WiFi.RSSI(),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned long)touchSeen, (unsigned long)tapEvents,
                  (int)chatInFlight);
  }

  delay(10);                     // CPU を少し休ませる
}
