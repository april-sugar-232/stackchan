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

// 吹き出しごと消す。Balloon は空文字なら何も描かない実装なので、
// 空を渡せば枠ごと消える。
void hideSpeech() {
  startSpeech("");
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
volatile bool replyFailed  = false;  // 通信に失敗した
volatile bool chatInFlight = false;  // いま問い合わせ中

// 返事が取れたので続けて音声にしてよい、の意味。ワーカーの中だけで使う。
bool replyReady2speak = false;

// 実際に声が鳴り始めた合図。loop() がこれを見て表情を変え、吹き出しを消す。
// 「返事が届いた」ではなく「声が出た」で切り替えたいので、専用のフラグを持つ。
volatile bool speechStarted = false;

// サーバーが返事と一緒に選んでくれた表情。文字列で来る。
char emotionBuf[16] = "neutral";

// サーバーの文字列を Avatar の表情に対応づける。
// 知らない値が来たら neutral にする（サーバー側を直しても焼き直さずに済む）。
Expression emotionToExpression(const char* name) {
  if (strcmp(name, "happy")  == 0) return Expression::Happy;
  if (strcmp(name, "sleepy") == 0) return Expression::Sleepy;
  if (strcmp(name, "doubt")  == 0) return Expression::Doubt;
  if (strcmp(name, "sad")    == 0) return Expression::Sad;
  if (strcmp(name, "angry")  == 0) return Expression::Angry;
  return Expression::Neutral;
}

char pendingPrompt[256];             // ワーカーに渡す質問文
volatile bool requestPending = false;  // ワーカーへの「投げてくれ」の合図
uint32_t chatStartedMs = 0;            // 問い合わせを始めた時刻（ハング検知用）

// 1往復に「会話の返事(約1秒)＋音声合成(約3秒)＋再生(音声の長さぶん)」が含まれるので、
// 以前の25秒では足りない。ハングの保険として機能しつつ、正常系を邪魔しない値にする。
const uint32_t CHAT_TIMEOUT_MS = 45000;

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

      const char* emotion = resDoc["emotion"] | "neutral";
      strncpy(emotionBuf, emotion, sizeof(emotionBuf) - 1);
      emotionBuf[sizeof(emotionBuf) - 1] = '\0';

      Serial.printf("[chat] reply: %s  (%s)\n", replyBuf, emotionBuf);
      replyReady2speak = true;
    }
  } else {
    Serial.printf("[chat] http failed: %s\n", http.errorToString(code).c_str());
    replyFailed = true;
  }

  http.end();
  // chatInFlight はここでは下ろさない。この後の音声再生まで含めて「1往復」なので、
  // ワーカー側で最後にまとめて下ろす。
}

// ---- 音声再生 ---------------------------------------------------------------
//
// サーバーが返すのは 24kHz / 16bit / モノラルの生PCM。ヘッダもデコードも無い。
// ただし1秒で48KBあり、3秒の返事でも146KB。内蔵RAM(260KB程度)に丸ごと載せるのは
// 危ないので、受け取りながら少しずつ鳴らす。
//
// 【重要】playRaw() はデータをコピーせず、渡したポインタを保持する。
// 再生が終わる前に書き換えると音が壊れる。
// キューは1チャンネルにつき2スロットしかないので、バッファを3つ順番に使えば
// 3周目に戻ってくる頃には必ず再生済みになっている。これが公式推奨の方法。

const size_t   AUDIO_BUFFERS     = 3;
const size_t   AUDIO_SAMPLES     = 2048;   // 1個 4096バイト ≒ 85ミリ秒ぶん
const uint32_t AUDIO_SAMPLE_RATE = 24000;
const int      AUDIO_CHANNEL     = 0;      // 効果音と取り合わないよう専用にする

int16_t audioBuf[AUDIO_BUFFERS][AUDIO_SAMPLES];   // 合計12KB

volatile bool speaking = false;

// 音声合成に失敗したとき用。通信断やサーバー停止で起こりうる。
// 黙って終わらせず、返事を吹き出しに出して内容だけでも伝える。
volatile bool ttsFailed  = false;
volatile int  ttsFailCode = 0;

// 口の開き具合(0.0〜1.0)。通信タスクが書き、loop() が Avatar に渡す。
volatile float mouthTarget = 0.0f;

// この音量で口を全開にする。声が小さくて口が動かないなら下げる。
const float MOUTH_FULL_OPEN_AMP = 6000.0f;

// 1チャンク内の平均音量を求める。全サンプル見る必要はないので4つおきに拾う。
float chunkAmplitude(const int16_t* samples, size_t count) {
  if (count == 0) return 0.0f;
  uint32_t sum = 0;
  size_t   n   = 0;
  for (size_t i = 0; i < count; i += 4) {
    int32_t v = samples[i];          // int16 のまま負を反転すると -32768 で溢れる
    sum += (v < 0) ? -v : v;
    n++;
  }
  return (n > 0) ? (float)sum / (float)n : 0.0f;
}

float amplitudeToMouth(float meanAbs) {
  float r = meanAbs / MOUTH_FULL_OPEN_AMP;
  if (r > 1.0f) r = 1.0f;
  if (r < 0.05f) r = 0.0f;           // 無音で口がプルプルしないように
  return r;
}

void playSpeech(const char* text) {
  uint32_t t0 = millis();

  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(20000);
  http.begin(String(SERVER_URL) + "/tts");
  http.addHeader("Content-Type", "application/json");

  JsonDocument req;
  req["text"] = text;
  String body;
  serializeJson(req, body);

  int code  = http.POST(body);
  int total = http.getSize();       // Content-Length。総量が分かると進行を管理しやすい
  Serial.printf("[tts] POST -> %d size=%d (%lums)\n",
                code, total, (unsigned long)(millis() - t0));

  if (code != 200) {
    Serial.printf("[tts] failed: %d %s\n", code, http.errorToString(code).c_str());
    ttsFailCode = code;
    ttsFailed   = true;      // loop() が吹き出しに逃がす
    http.end();
    return;
  }

  WiFiClient* stream = http.getStreamPtr();
  size_t bufIdx   = 0;
  int    received = 0;
  float  chunkAmp[AUDIO_BUFFERS] = {0.0f};   // バッファごとの音量。口パクに使う
  speaking = true;

  while (http.connected() && (total < 0 || received < total)) {
    size_t want = AUDIO_SAMPLES * sizeof(int16_t);
    if (total > 0 && (size_t)(total - received) < want) {
      want = total - received;
    }

    // バッファ1個ぶん受信する
    uint8_t* dst    = (uint8_t*)audioBuf[bufIdx];
    size_t   filled = 0;
    uint32_t idleSince = millis();
    while (filled < want) {
      int avail = stream->available();
      if (avail > 0) {
        size_t n = stream->read(dst + filled, min((size_t)avail, want - filled));
        filled += n;
        idleSince = millis();
      } else if (millis() - idleSince > 5000) {
        Serial.println("[tts] 続きが来ないので打ち切る");
        break;
      } else {
        vTaskDelay(pdMS_TO_TICKS(2));
      }
    }
    if (filled < sizeof(int16_t)) break;
    received += filled;

    // このチャンクの音量を覚えておく（鳴るのはもう少し先）
    chunkAmp[bufIdx] = chunkAmplitude(audioBuf[bufIdx], filled / sizeof(int16_t));

    // キューに積む。満杯なら false が返るので空くまで待つ。
    bool isFirstChunk = (received == (int)filled);
    while (!M5.Speaker.playRaw(audioBuf[bufIdx], filled / sizeof(int16_t),
                               AUDIO_SAMPLE_RATE, false, 1, AUDIO_CHANNEL)) {
      vTaskDelay(pdMS_TO_TICKS(2));
    }
    if (isFirstChunk) {
      speechStarted = true;    // ここが実際に声の出る瞬間。loop() が顔を切り替える
    }

    // 口は「いま鳴っている音」に合わせる。
    // 積んだ直後にキューへ入っているのは「1つ前」と「今積んだぶん」の2つで、
    // 実際に鳴っているのは1つ前。そのぶんずらさないと口が音より先に動く。
    mouthTarget = amplitudeToMouth(chunkAmp[(bufIdx + AUDIO_BUFFERS - 1) % AUDIO_BUFFERS]);

    bufIdx = (bufIdx + 1) % AUDIO_BUFFERS;
  }

  http.end();

  // 鳴らし終わるまで待つ。ここで抜けるとバッファを再利用して音が壊れる。
  // 残りを鳴らしている間も口は動かしたいので、最後のチャンクの音量を維持する。
  while (M5.Speaker.isPlaying(AUDIO_CHANNEL)) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  mouthTarget = 0.0f;   // 喋り終わったら口を閉じる
  speaking = false;

  Serial.printf("[tts] done. %d bytes = %.1f秒ぶん, 合計 %lums\n",
                received, received / (float)(AUDIO_SAMPLE_RATE * sizeof(int16_t)),
                (unsigned long)(millis() - t0));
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

      doChat();                    // 文字の返事をもらう（吹き出しはここで出る）

      if (replyReady2speak) {      // 返事が取れていれば、続けて声にする
        replyReady2speak = false;
        playSpeech(replyBuf);
      }

      chatInFlight = false;        // 声を出し終えて、ようやく1往復ぶん完了
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void askServer(const char* prompt) {
  if (chatInFlight) return;

  strncpy(pendingPrompt, prompt, sizeof(pendingPrompt) - 1);
  pendingPrompt[sizeof(pendingPrompt) - 1] = '\0';

  replyFailed = false;
  speechStarted = false;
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
    // 吹き出しは1ページ全角8文字。長いとページ送りになり、
    // 読み終わる前に次のページへ行って中途半端に見える。1ページに収める。
    startSpeech("話しかけてね");

    // 起動チャイム。ここで音が出れば、スピーカーのハードは正常と確定できる。
    // tone(周波数Hz, 長さms) は鳴らし終わるのを待たずに戻るので、
    // 続けて鳴らすには少し間を空ける必要がある。
    Serial.printf("[spk] enabled=%d volume=%d\n",
                  (int)M5.Speaker.isEnabled(), M5.Speaker.getVolume());
    M5.Speaker.tone(784, 120, 1);   // ソ
    delay(140);
    M5.Speaker.tone(988, 120, 1);   // シ
    delay(140);
    M5.Speaker.tone(1319, 200, 1);  // ミ（1オクターブ上）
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

  // 口の開き具合を反映する。通信タスクが音量から計算した値をここで渡す。
  // Avatar 側に自動の口アニメーションは無いので、書いた値がそのまま出る。
  avatar.setMouthOpenRatio(mouthTarget);

  auto touch = M5.Touch.getDetail();
  if (touch.isPressed()) touchSeen++;
  if (touch.wasPressed()) tapEvents++;

  // 画面をタップしたら次の質問を投げる。
  if (touch.wasPressed()) {
    if (WiFi.status() != WL_CONNECTED) {
      // 起動直後など、まだ繋がっていないうちに触られた場合。
      // ここで弾かないと「返事がこなかった」と出て、原因が分かりにくい。
      Serial.println("[touch] Wi-Fi未接続なので無視");
      M5.Speaker.tone(220, 150, 1);   // 低い音で「まだだよ」
      avatar.setExpression(Expression::Sleepy);
      startSpeech("まだまってね");
    } else if (chatInFlight) {
      Serial.println("[touch] 返事待ちなので無視");   // 連打しても API は飛ばない
    } else {
      M5.Speaker.tone(1047, 60, 1);   // タップの手応え
      avatar.setExpression(Expression::Neutral);   // 考え中は素の顔でいる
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

  // 声が出た瞬間に、表情を変えて「んーと」を消す。
  //
  // 返事の文字が届いた時点（約1秒）でやると、そこから発声（約4秒）までの間、
  // 表情だけ先に変わって黙っている状態になり、ちぐはぐに見える。
  // 音・口・表情の変化を同じ瞬間に揃えるため、発声開始まで待つ。
  if (speechStarted) {
    speechStarted = false;
    avatar.setExpression(emotionToExpression(emotionBuf));
    hideSpeech();
  }

  if (replyFailed) {
    replyFailed = false;
    avatar.setExpression(Expression::Sad);
    startSpeech("サーバーがないよ");
  }

  // 声が出せなかったときは、せめて内容を読めるようにする。
  // 無言で終わると壊れたようにしか見えないため。
  if (ttsFailed) {
    ttsFailed = false;
    Serial.printf("[tts] 声にできなかった(%d)ので吹き出しに出す\n", ttsFailCode);
    avatar.setExpression(emotionToExpression(emotionBuf));   // 声が無くても表情は出す
    startSpeech(replyBuf);
  }

  // 喋り終わったら素の顔に戻す。
  // 表情は返事の内容に合わせて変えているが、いつまでも残すと不自然なため。
  static bool wasSpeaking = false;
  if (wasSpeaking && !speaking) {
    avatar.setExpression(Expression::Neutral);
  }
  wasSpeaking = speaking;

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
