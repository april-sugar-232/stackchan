// スタックちゃん / M5Stack CoreS3
// 画面をタップして話しかけると、サーバー経由で Gemini が声のまま聞き取り、
// 表情つきの返事を声で返す。

#include <M5Unified.h>
#include <M5StackChan.h>   // 公式スタックチャンの首・ライトバー・頭タッチ
#include <Avatar.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <string.h>
#include <math.h>
#include <esp_camera.h>
#include <img_converters.h>   // fmt2jpg

#include "secrets.h"   // WIFI_SSID / WIFI_PASSWORD / SERVER_URL。Gitには上げない

using namespace m5avatar;

Avatar avatar;

// ---- しゃべり演出 -----------------------------------------------------------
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

// Balloon は折り返さないので、1ページに入るのは全角8文字まで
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

// 吹き出しごと消す（空文字を渡すと Balloon は何も描かない）
void hideSpeech() {
  startSpeech("");
}

// ---- ライトバー（いま何をしているか）-----------------------------------------
// **吹き出しの代わり。** 「きいてるよ」「んーと」を文字で出すと画面がうるさいので、
// 色で伝える。特に**タップせずに会話が続くようになったので、「いま聞いている」が
// 分からないと喋り出せない**。ここが実質の合図になる。

enum class Status { Idle, Listening, Thinking, Speaking, Error };

// 卓上で眩しくない程度に抑える。明るすぎるなら下げる。
const uint8_t LED_LEVEL = 60;

// 反映は I2C 越し（IOエキスパンダ）なので、**変わったときだけ書く**。
// 毎回書くとタッチと同じバスを取り合う。
void setStatus(Status s) {
  static Status current = Status::Idle;
  static bool   first   = true;
  if (!first && s == current) return;
  first   = false;
  current = s;

  switch (s) {
    case Status::Idle:      M5StackChan.showRgbColor(0, 0, 0); break;
    case Status::Listening: M5StackChan.showRgbColor(0, LED_LEVEL, 0); break;            // 緑: どうぞ
    case Status::Thinking:  M5StackChan.showRgbColor(0, 0, LED_LEVEL); break;            // 青: 考え中
    case Status::Speaking:  M5StackChan.showRgbColor(0, LED_LEVEL / 2, LED_LEVEL / 2); break;
    case Status::Error:     M5StackChan.showRgbColor(LED_LEVEL, 0, 0); break;            // 赤
  }
}

// エラーの赤はすぐ消えると気づけないので、この時刻まで出し続ける。
uint32_t errorUntilMs = 0;
void flashError() { errorUntilMs = millis() + 3000; }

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

// NTP で時刻を合わせる。電池式の時計が無いので起動のたびに取り直す。
// 狂っていると HTTPS の証明書検証が通らない。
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
// 通信は chatWorker（常駐タスク）が担当し、loop() は回し続ける。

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

// 声で誘われて遊びが始まるときの合図。"none" 以外なら返事のあとで始める。
char gameBuf[16] = "none";

// 知らない値が来たら neutral にする（サーバー側を直しても焼き直さずに済む）。
Expression emotionToExpression(const char* name) {
  if (strcmp(name, "happy")  == 0) return Expression::Happy;
  if (strcmp(name, "sleepy") == 0) return Expression::Sleepy;
  if (strcmp(name, "doubt")  == 0) return Expression::Doubt;
  if (strcmp(name, "sad")    == 0) return Expression::Sad;
  if (strcmp(name, "angry")  == 0) return Expression::Angry;
  return Expression::Neutral;
}

volatile bool requestPending = false;  // ワーカーへの「録って投げてくれ」の合図
uint32_t chatStartedMs = 0;            // 1往復を始めた時刻（ハング検知用）

// 1往復＝録音（最大30秒）＋送信＋会話＋音声合成＋再生。
// ハングの保険なので、個別のHTTPタイムアウトの合計より長く取る。
// ここが先に切れると、正常に動いている途中で割り込んでしまう。
const uint32_t CHAT_TIMEOUT_MS = 120000;

// ---- 音の大きさ --------------------------------------------------------------
// 録音では喋り終わりの判定に、再生では口の開き具合に使う。

// 平均音量を求める。全サンプル見る必要はないので4つおきに拾う。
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

// ---- マイク -----------------------------------------------------------------
// 【重要】マイクとスピーカーは同じI2Sポートを共有していて同時に使えない。
// 録音の前後で必ず付け替える（CLAUDE.md 参照）。

const uint32_t MIC_SAMPLE_RATE = 16000;   // Gemini に渡す音声のサンプリングレート

// 上限。ふつうは喋り終わりで打ち切られるので、ここまで録るのは無言で粘ったときだけ。
const uint32_t RECORD_SECONDS  = 30;
const size_t   RECORD_SAMPLES  = MIC_SAMPLE_RATE * RECORD_SECONDS;

// 1秒32KB、30秒で960KB。内蔵RAMには入らないので PSRAM に置く（8MBあるので余裕）。
int16_t* recBuf = nullptr;

volatile bool micActive    = false;   // 録音中。この間スピーカーは使えない
volatile bool heardNothing = false;   // 何も聞こえなかった（API は叩いていない）

// 0.1秒ずつに区切って積む。
//
// キューは2スロットあり、消費側と生産側は別のスロットを触るので、片方を録音している
// 最中にもう片方を積める。積み続けるかぎり繋ぎ目は空かない。
// さらに record() は空きが出るまで待つので、戻ってきた時点で2つ前のチャンクは
// 録り終わっている。これを使って「もう喋り終わったか」を判断する。
const size_t CHUNK_SAMPLES = MIC_SAMPLE_RATE / 10;
const size_t MAX_CHUNKS    = RECORD_SECONDS * 10;

const int FLOOR_CHUNKS     = 5;    // 最初の0.5秒を暗騒音として測る
const int SILENCE_CHUNKS   = 15;   // 1.5秒 静かなら喋り終わったとみなす

// 喋り出しを待つ時間。タップ直後は「すぐ喋る」つもりなので短くてよいが、
// **返事のあとは考える間があるので長めに取る**。ここが短いと会話が勝手に終わる。
const int NO_SPEECH_CHUNKS      = 40;   // 4秒（タップで始めたとき）
const int NO_SPEECH_CHUNKS_CONT = 60;   // 6秒（返事に続けて聞くとき）

// 喋り終わり（または上限）まで録る。録れたサンプル数を返す。0 は使える音が無かった。
// noSpeechChunks は「喋り出しを待つ上限」。
size_t recordVoice(int noSpeechChunks) {
  // 効果音を鳴らし切ってから付け替える。録音中は鳴らせない。
  while (M5.Speaker.isPlaying()) { vTaskDelay(pdMS_TO_TICKS(5)); }

  micActive = true;
  M5.Speaker.end();
  M5.Mic.begin();

  uint32_t t0 = millis();
  size_t   queued      = 0;
  bool     heardSpeech = false;
  int      silentRun   = 0;
  int32_t  floorSum    = 0;
  int32_t  speechLevel = 0;     // これを超えたら「喋り出した」
  int32_t  silenceLevel = 0;    // これを下回ったら「静か」
  int32_t  loudest     = 0;
  const char* why = "じかんいっぱい";

  while (queued < MAX_CHUNKS) {
    if (!M5.Mic.record(recBuf + queued * CHUNK_SAMPLES, CHUNK_SAMPLES, MIC_SAMPLE_RATE)) {
      Serial.println("[mic] record() が受け付けられなかった");
      why = "録音できない";
      break;
    }
    queued++;

    if (queued < 3) continue;            // まだ録り終わったチャンクが無い
    size_t idx = queued - 3;             // ここは確実に録り終わっている
    int32_t level = (int32_t)chunkAmplitude(recBuf + idx * CHUNK_SAMPLES, CHUNK_SAMPLES);
    if (level > loudest) loudest = level;

    // しきい値は固定値にせず、最初の0.5秒で測った暗騒音から決める。
    // 静かな部屋とうるさい部屋で同じ数字は使えないため。
    if (idx < (size_t)FLOOR_CHUNKS) {
      floorSum += level;
      if (idx == (size_t)FLOOR_CHUNKS - 1) {
        int32_t noiseFloor = floorSum / FLOOR_CHUNKS;
        speechLevel  = noiseFloor * 4 + 150;
        silenceLevel = noiseFloor * 2 + 60;
        Serial.printf("[mic] 暗騒音=%ld しゃべり出し>%ld 無音<%ld\n",
                      (long)noiseFloor, (long)speechLevel, (long)silenceLevel);
      }
      continue;
    }

    if (!heardSpeech) {
      if (level > speechLevel) {
        heardSpeech = true;
        Serial.printf("[mic] しゃべり出しを検知 (%.1f秒)\n", idx / 10.0f);
      } else if (idx >= (size_t)noSpeechChunks) {
        why = "なにも聞こえない";
        break;
      }
    } else {
      silentRun = (level < silenceLevel) ? silentRun + 1 : 0;
      if (silentRun >= SILENCE_CHUNKS) {
        why = "しゃべり終わった";
        break;
      }
    }
  }

  // 積んだぶんが録り終わるまで待つ。待たずに end() すると最後が欠ける。
  while (M5.Mic.isRecording()) { vTaskDelay(pdMS_TO_TICKS(5)); }

  // 録り終わってからスピーカーに戻す。逆順にすると I2S を奪われて録音が壊れる。
  M5.Mic.end();
  M5.Speaker.begin();
  micActive = false;

  size_t recorded = queued * CHUNK_SAMPLES;
  Serial.printf("[mic] 録音おわり %s %.1f秒 いちばん大きい音=%ld (%lums)\n",
                why, recorded / (float)MIC_SAMPLE_RATE, (long)loudest,
                (unsigned long)(millis() - t0));

  // 喋り出しを検知できていなければ送らない。
  // 無音を投げても「聞こえなかった」が返るだけで、待ち時間と API 代が無駄になる。
  return heardSpeech ? recorded : 0;
}

// 録った音声をそのままサーバーへ送り、返事をもらう。
// 音声認識は挟まない（Gemini が音声を直接聞ける）。
void doChatVoice(size_t samples) {
  // タイムアウトは CHAT_TIMEOUT_MS より短くすること。
  // こちらが先に諦めれば「サーバーにつながらない」と原因が分かる形で失敗できる。
  uint32_t t0 = millis();
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(45000);          // 最大960KB 送ってから返事を待つので長めに取る
  http.begin(String(SERVER_URL) + "/chat-voice");
  http.addHeader("Content-Type", "application/octet-stream");
  http.addHeader("X-Sample-Rate", String(MIC_SAMPLE_RATE));

  int code = http.POST((uint8_t*)recBuf, samples * sizeof(int16_t));
  Serial.printf("[chat] POST -> %d  %.1f秒ぶん (%lums, rssi=%d)\n",
                code, samples / (float)MIC_SAMPLE_RATE,
                (unsigned long)(millis() - t0), WiFi.RSSI());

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

      const char* game = resDoc["game"] | "none";
      strncpy(gameBuf, game, sizeof(gameBuf) - 1);
      gameBuf[sizeof(gameBuf) - 1] = '\0';

      // 何と聞こえたか。うまく会話できないときに、マイクの問題か
      // 受け答えの問題かを切り分けるのに要る。
      Serial.printf("[chat] heard: %s\n", resDoc["heard"] | "(聞き取れなかった)");
      Serial.printf("[chat] reply: %s  (%s)\n", replyBuf, emotionBuf);
      replyReady2speak = true;
    }
  } else {
    Serial.printf("[chat] http failed: %s\n", http.errorToString(code).c_str());
    replyFailed = true;
  }

  http.end();
  // chatInFlight はここでは下ろさない。音声再生まで含めて「1往復」なので、
  // ワーカー側で最後にまとめて下ろす。
}

// ---- 音声再生 ---------------------------------------------------------------
// 24kHz/16bit/モノラルの生PCM を、受け取りながら鳴らす（1秒48KB あり全部は載らない）。
//
// 【重要】playRaw() はコピーせず、渡したポインタを保持する。
// 再生が終わる前に書き換えると音が壊れる。

const size_t   AUDIO_BUFFERS     = 3;      // キューは2スロットなので、3個で回せば安全
const size_t   AUDIO_SAMPLES     = 2048;   // 1個 4096バイト ≒ 85ミリ秒ぶん
const uint32_t AUDIO_SAMPLE_RATE = 24000;
const int      AUDIO_CHANNEL     = 0;      // 効果音と取り合わないよう専用にする

int16_t audioBuf[AUDIO_BUFFERS][AUDIO_SAMPLES];   // 合計12KB

volatile bool speaking = false;

// 音声合成に失敗したら、黙って終わらせず返事を吹き出しに逃がす。
volatile bool ttsFailed  = false;
volatile int  ttsFailCode = 0;

// 口の開き具合(0.0〜1.0)。通信タスクが書き、loop() が Avatar に渡す。
volatile float mouthTarget = 0.0f;

// この音量で口を全開にする。声が小さくて口が動かないなら下げる。
const float MOUTH_FULL_OPEN_AMP = 6000.0f;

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
  // サーバーは生成しながら流してくるので総量が分からず、-1 が返る。
  // 終わりは切断で知る（受信ループの stream->connected() を見ている）。
  int total = http.getSize();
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
      } else if (!stream->connected()) {
        // サーバーが接続を切った＝これで終わり。**この判定が無いと、最後の
        // 半端なバッファで 5秒 待たされ、語尾だけ遅れて鳴る。**
        // Content-Length が無い（総量が分からない）ので、終わりは切断で知る。
        break;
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

    // いま鳴っているのはキューの1つ前のチャンク。ずらさないと口が音より先に動く。
    mouthTarget = amplitudeToMouth(chunkAmp[(bufIdx + AUDIO_BUFFERS - 1) % AUDIO_BUFFERS]);

    bufIdx = (bufIdx + 1) % AUDIO_BUFFERS;
  }

  http.end();

  // 鳴らし終わるまで待つ。ここで抜けるとバッファを再利用して音が壊れる。
  while (M5.Speaker.isPlaying(AUDIO_CHANNEL)) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  mouthTarget = 0.0f;   // 喋り終わったら口を閉じる
  speaking = false;

  Serial.printf("[tts] done. %d bytes = %.1f秒ぶん, 合計 %lums\n",
                received, received / (float)(AUDIO_SAMPLE_RATE * sizeof(int16_t)),
                (unsigned long)(millis() - t0));
}

// ---- あっち向いてホイ --------------------------------------------------------
// **テンポと公平さが要るところは本体だけで済ませ、指の向きの判定だけ PC に任せる。**
// 向きは写真を見る前に乱数で決める（後出しにならない）。
// カメラは首と一緒に動くので、**撮り終わってから首を振る**。
//
// 進行はワーカーが受け持ち、カメラの開け閉め・首・表情は loop() に頼む。
// カメラの開け閉めは I2C を使うので、タッチを読んでいる loop() と同じ流れで行う。

const size_t   SHOT_WIDTH       = 320;
const size_t   SHOT_HEIGHT      = 240;
const size_t   SHOT_BYTES       = SHOT_WIDTH * SHOT_HEIGHT * 2;   // RGB565
const int      SHOT_COUNT       = 3;     // 1枚だと取りこぼすので多数決にする
const uint32_t SHOT_DELAY_MS    = 300;   // 「ホイ」の声が出てから、指が振り切れるまでの間
const uint32_t SHOT_INTERVAL_MS = 100;
const uint32_t CAMERA_WARMUP_MS = 800;   // 開いた直後は明るさの調整が済んでいない
const int      UNSEEN_LIMIT     = 3;     // 続けて見えなければ、相手がいないとみなして終わる

// 向きは写真の中の向きで揃える。写真の右を見るのは yaw がプラスの方向（実測）。
// 指と首を同じ基準で比べるので、写真が鏡像かどうかは結果に影響しない。
enum GameLook { LOOK_NONE = -1, LOOK_UP, LOOK_LEFT, LOOK_RIGHT, LOOK_FRONT };
const char* const LOOK_NAMES[] = { "up", "left", "right" };

enum CameraRequest { CAMERA_IDLE, CAMERA_OPEN, CAMERA_CLOSE };

volatile int  cameraRequest = CAMERA_IDLE;
volatile bool cameraOpened  = false;
volatile int  gameLook      = LOOK_NONE;   // loop() が首を動かす
volatile int  gameFace      = -1;          // loop() が表情を変える（Expression の値）
volatile bool clipPlaying   = false;

struct VoiceClip {
  const char* id;
  int16_t*    pcm;
  size_t      samples;
};

enum ClipId { CLIP_ACCHI, CLIP_HOI, CLIP_SAFE, CLIP_CAUGHT, CLIP_UNSEEN, CLIP_COUNT };

// 一度受け取ったら電源を切るまで持っておく（合計で数百KB。PSRAM に置く）
VoiceClip clips[CLIP_COUNT] = {
  { "acchi",  nullptr, 0 },
  { "hoi",    nullptr, 0 },
  { "safe",   nullptr, 0 },
  { "caught", nullptr, 0 },
  { "unseen", nullptr, 0 },
};

uint8_t* shotBuf[SHOT_COUNT] = { nullptr };

bool fetchClip(VoiceClip& clip) {
  if (clip.pcm != nullptr) return true;

  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(20000);          // サーバーがまだ合成している最中のことがある
  http.begin(String(SERVER_URL) + "/game-voice?id=" + clip.id);
  int code  = http.GET();
  int total = http.getSize();
  if (code != 200 || total <= 0) {
    Serial.printf("[game] セリフ %s を受け取れない: %d\n", clip.id, code);
    http.end();
    return false;
  }

  uint8_t* buf = (uint8_t*)heap_caps_malloc(total, MALLOC_CAP_SPIRAM);
  if (buf == nullptr) {
    http.end();
    return false;
  }

  WiFiClient* stream = http.getStreamPtr();
  int      received  = 0;
  uint32_t idleSince = millis();
  while (received < total && millis() - idleSince < 5000) {
    int avail = stream->available();
    if (avail > 0) {
      received += stream->read(buf + received, min(avail, total - received));
      idleSince = millis();
    } else {
      vTaskDelay(pdMS_TO_TICKS(2));
    }
  }
  http.end();

  if (received < total) {
    free(buf);
    return false;
  }
  clip.pcm     = (int16_t*)buf;
  clip.samples = total / sizeof(int16_t);
  return true;
}

// 鳴らし始めるだけで戻る。「ホイ」は鳴っている最中に写真を撮るため。
void startClip(const VoiceClip& clip) {
  clipPlaying = true;
  mouthTarget = 0.7f;
  M5.Speaker.playRaw(clip.pcm, clip.samples, AUDIO_SAMPLE_RATE, false, 1, AUDIO_CHANNEL);
}

void waitClip() {
  while (M5.Speaker.isPlaying(AUDIO_CHANNEL)) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  mouthTarget = 0.0f;
  clipPlaying = false;
}

void playClip(const VoiceClip& clip) {
  startClip(clip);
  waitClip();
}

// loop() にカメラの開け閉めを頼み、終わるまで待つ。
void requestCamera(CameraRequest request) {
  cameraRequest = request;
  while (cameraRequest != CAMERA_IDLE) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

bool prepareGame() {
  for (int i = 0; i < CLIP_COUNT; i++) {
    if (!fetchClip(clips[i])) return false;
  }
  for (int i = 0; i < SHOT_COUNT; i++) {
    if (shotBuf[i] == nullptr) {
      shotBuf[i] = (uint8_t*)heap_caps_malloc(SHOT_BYTES, MALLOC_CAP_SPIRAM);
      if (shotBuf[i] == nullptr) return false;
    }
  }
  return true;
}

// JPEG に圧縮すると1枚 100ms かかり、その間は首を振れない。
// **生のまま写し取っておき、圧縮は首を振ってから行う。**
bool captureShots() {
  // 最新を取る設定でも、最初の1枚は少し前のものが返る
  camera_fb_t* fb = esp_camera_fb_get();
  if (fb) esp_camera_fb_return(fb);

  for (int i = 0; i < SHOT_COUNT; i++) {
    fb = esp_camera_fb_get();
    if (fb == nullptr || fb->len != SHOT_BYTES) {
      if (fb) esp_camera_fb_return(fb);
      Serial.println("[game] 写真が撮れなかった");
      return false;
    }
    memcpy(shotBuf[i], fb->buf, SHOT_BYTES);
    esp_camera_fb_return(fb);
    if (i + 1 < SHOT_COUNT) vTaskDelay(pdMS_TO_TICKS(SHOT_INTERVAL_MS));
  }
  return true;
}

// 撮った写真を PC に送り、指の向き（up / left / right / none）を受け取る。
bool judgeShots(char* result, size_t resultSize) {
  uint32_t t0 = millis();
  uint8_t* jpg[SHOT_COUNT] = { nullptr };
  size_t   len[SHOT_COUNT] = { 0 };
  size_t   total = 0;
  bool     ok    = true;

  for (int i = 0; i < SHOT_COUNT && ok; i++) {
    ok = fmt2jpg(shotBuf[i], SHOT_BYTES, SHOT_WIDTH, SHOT_HEIGHT, PIXFORMAT_RGB565, 80, &jpg[i], &len[i]);
    total += len[i];
  }

  uint8_t* body = ok ? (uint8_t*)heap_caps_malloc(total, MALLOC_CAP_SPIRAM) : nullptr;
  String   sizes;
  size_t   offset = 0;
  for (int i = 0; i < SHOT_COUNT; i++) {
    if (body != nullptr) {
      memcpy(body + offset, jpg[i], len[i]);
      offset += len[i];
      if (i > 0) sizes += ",";
      sizes += String(len[i]);
    }
    free(jpg[i]);
  }
  if (body == nullptr) {
    Serial.println("[game] JPEG にできなかった");
    return false;
  }

  HTTPClient http;
  http.setConnectTimeout(3000);
  http.setTimeout(5000);
  http.begin(String(SERVER_URL) + "/game-judge");
  http.addHeader("Content-Type", "application/octet-stream");
  http.addHeader("X-Frame-Sizes", sizes);
  int code = http.POST(body, total);

  bool judged = false;
  if (code == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      strncpy(result, doc["dir"] | "none", resultSize - 1);
      result[resultSize - 1] = '\0';
      judged = true;
    }
  }
  http.end();
  free(body);

  Serial.printf("[game] 判定 %s -> %d %uB (%lums)\n",
                judged ? result : "(失敗)", code, (unsigned)total,
                (unsigned long)(millis() - t0));
  return judged;
}

// 締めのひとことは内容が毎回違うので、ふつうの音声合成で言う。
void sayGameResult(const char* text, const char* emotion) {
  strncpy(replyBuf, text, sizeof(replyBuf) - 1);
  replyBuf[sizeof(replyBuf) - 1] = '\0';
  strncpy(emotionBuf, emotion, sizeof(emotionBuf) - 1);
  emotionBuf[sizeof(emotionBuf) - 1] = '\0';
  playSpeech(replyBuf);
}

// つかまるまで繰り返す。通信に失敗したら replyFailed を立てて戻る。
void runAcchimuite() {
  // 始まったらすぐ正面で止まる。よそ見は会話中（chatInFlight）なので起きない
  gameLook = LOOK_FRONT;
  gameFace = (int)Expression::Neutral;

  if (!prepareGame()) {
    replyFailed = true;
    return;
  }

  requestCamera(CAMERA_OPEN);
  if (!cameraOpened) {
    sayGameResult("ごめん、カメラが使えないみたい。", "sad");
    return;
  }
  vTaskDelay(pdMS_TO_TICKS(CAMERA_WARMUP_MS));

  int  dodged = 0;
  int  unseen = 0;
  bool caught = false;

  while (!caught && unseen < UNSEEN_LIMIT) {
    chatStartedMs = millis();      // 見張りは1ラウンドごとに張り直す
    gameFace = (int)Expression::Neutral;
    gameLook = LOOK_FRONT;
    vTaskDelay(pdMS_TO_TICKS(500));   // 正面に戻りきってから掛け声を始める

    playClip(clips[CLIP_ACCHI]);

    int look = random(3);          // 写真を見る前に決める
    startClip(clips[CLIP_HOI]);
    vTaskDelay(pdMS_TO_TICKS(SHOT_DELAY_MS));
    bool shot = captureShots();
    gameLook = look;
    waitClip();

    char finger[8] = "none";
    if (!shot || !judgeShots(finger, sizeof(finger))) {
      replyFailed = true;
      break;
    }
    Serial.printf("[game] 首=%s 指=%s\n", LOOK_NAMES[look], finger);

    if (strcmp(finger, "none") == 0) {
      unseen++;
      gameFace = (int)Expression::Doubt;
      if (unseen < UNSEEN_LIMIT) playClip(clips[CLIP_UNSEEN]);
    } else if (strcmp(finger, LOOK_NAMES[look]) == 0) {
      caught = true;
      gameFace = (int)Expression::Sad;
      playClip(clips[CLIP_CAUGHT]);
    } else {
      unseen = 0;
      dodged++;
      gameFace = (int)Expression::Happy;
      playClip(clips[CLIP_SAFE]);
    }
  }

  requestCamera(CAMERA_CLOSE);
  gameLook = LOOK_FRONT;
  gameFace = (int)Expression::Neutral;
  vTaskDelay(pdMS_TO_TICKS(400));

  if (replyFailed) return;

  char text[64];
  if (!caught) {
    sayGameResult("手が見えないから、おしまいにするね。", "doubt");
  } else if (dodged == 0) {
    sayGameResult("いきなりつかまっちゃった。くやしい！", "sad");
  } else {
    snprintf(text, sizeof(text), "%d回よけたよ！", dodged);
    sayGameResult(text, "happy");
  }
}

// 常駐ワーカー。起動時に1つだけ作り、仕事が来るのを待ち続ける。
// リクエストのたびに xTaskCreate する形にしてはいけない（理由は CLAUDE.md）。
void chatWorker(void* param) {
  for (;;) {
    if (requestPending) {
      requestPending = false;

      // **喋り終わったら、タップを待たずにもう一度聞く。** 黙ればそこで会話が終わる。
      // 1往復ごとにタップさせると会話が続けられないため。
      // 再生を終えてからマイクを開くので、マイクとスピーカーの排他は今までどおり。
      bool firstTurn = true;
      for (;;) {
        // **見張りは1往復ごとに張り直す。** CHAT_TIMEOUT_MS は1往復ぶんの長さなので、
        // 会話が続くと普通に超えて、喋っている途中で打ち切られてしまう。
        chatStartedMs = millis();

        // 聞く（この間スピーカーは止まる）。喋り終われば上限を待たずに切り上げる。
        size_t samples = recordVoice(firstTurn ? NO_SPEECH_CHUNKS : NO_SPEECH_CHUNKS_CONT);
        if (samples == 0) {
          // **続きを聞いている最中の無音は「会話が終わった」の合図**なので黙って抜ける。
          // 最初の1回だけは、マイクが拾えなかったことを伝える（黙って終わると
          // 固まったのと区別が付かない）。
          if (firstTurn) heardNothing = true;
          break;
        }
        firstTurn = false;

        doChatVoice(samples);        // 音声を送って返事をもらう
        if (!replyReady2speak) break;  // 通信に失敗した。loop() が表示する
        replyReady2speak = false;

        playSpeech(replyBuf);
        if (ttsFailed) break;        // 声が出ていないので、続けて聞いても仕方がない

        if (strcmp(gameBuf, "acchimuite") == 0) {
          runAcchimuite();
          if (replyFailed || ttsFailed) break;
        }
      }

      chatInFlight = false;          // 会話がひと区切りついた
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

// 「録音して話しかける」1往復を始める。実際の仕事はワーカーがやる。
void startVoiceTurn() {
  if (chatInFlight) return;

  replyFailed = false;
  speechStarted = false;
  chatStartedMs = millis();
  chatInFlight = true;
  requestPending = true;      // これを最後に立てる。ワーカーが走り出す合図
  Serial.println("[chat] 録音を始める");
}

// ---- 首 ---------------------------------------------------------------------
//
// 角度の単位は 10 = 1度。左右(yaw)は 0 が正面、上下(pitch)は 0 が水平で、
// 【上にしか動かない】。だから普段の姿勢を少し上向きにしておき、
// うなずきはそこから「下へ振る」形で作る（NOTES.md 参照）。
//
// Motion.move() は【すぐ返る】。BSP が専用タスクで補間するので、ここでは
// 「いつ、どの姿勢を指示するか」だけを見ればいい。loop() は止まらない。

const int NECK_HOME_YAW   = 0;
const int NECK_HOME_PITCH = 150;   // 15度。ここを基準にして上下に振る

// ひとコマ。この姿勢を指示して、hold ミリ秒待ってから次へ進む。
// hold は「動き終わるまでの時間」も兼ねるので、短すぎると次のコマに追い越される。
struct NeckFrame {
  int      yaw;
  int      pitch;
  int      speed;   // 0-1000
  uint32_t hold;
};

// うれしい → うなずく。
// 基準（15度）から下は5度しか残っていないので、【一度上げてから振り下ろす】。
// 実際の人のうなずきもこう動くし、こうしないと振り幅が足りず伝わらない。
// バネの補間は【行き過ぎない】ようになっているので、オーバーシュートは自分で書く。
// 下げすぎたあと上に戻しすぎ、そこから落ち着く、の後半2コマがそれ。
const NeckFrame NECK_NOD[] = {
  { NECK_HOME_YAW,             240, 700, 220 },   // 反動をつけて一度上げる
  { NECK_HOME_YAW,              60, 800, 300 },   // ぐっと下げる（振り幅18度）
  { NECK_HOME_YAW,             260, 650, 260 },   // 勢いで行き過ぎる
  { NECK_HOME_YAW, NECK_HOME_PITCH, 400, 320 },   // 落ち着く
};

// 困惑 → 首をかしげる。
// 傾ける軸（ロール）は無いので、横向きと上向きを混ぜて「かしげてる風」にする。
const NeckFrame NECK_TILT[] = {
  { NECK_HOME_YAW, NECK_HOME_PITCH, 400, 150 },
  {          -220,             230, 350, 1100 },   // 斜め上を見て「ん？」
  { NECK_HOME_YAW, NECK_HOME_PITCH, 250, 300 },
};

// 感情なし → 正面に戻るだけ
const NeckFrame NECK_FRONT[] = {
  { NECK_HOME_YAW, NECK_HOME_PITCH, 300, 300 },
};

const size_t NECK_MAX_FRAMES = 4;
NeckFrame neckFrames[NECK_MAX_FRAMES];
size_t    neckFrameCount = 0;
size_t    neckFrameIndex = 0;
uint32_t  neckNextMs     = 0;
bool      neckBusy       = false;
uint32_t  neckIdleAtMs   = 0;   // 次によそ見する時刻

// 次のよそ見を 5〜15秒後に予約する。一定の間隔にすると機械に見えるので毎回ばらす。
void scheduleGlance() {
  neckIdleAtMs = millis() + random(5000, 15001);
}

void neckPlay(const NeckFrame* frames, size_t count) {
  if (count > NECK_MAX_FRAMES) count = NECK_MAX_FRAMES;
  memcpy(neckFrames, frames, count * sizeof(NeckFrame));
  neckFrameCount = count;
  neckFrameIndex = 0;
  neckNextMs     = 0;   // 次の updateNeck() で1コマ目を出す
  neckBusy       = true;
}

// サーボの応答を待つ。首を動かす前に必ず通すこと。
//
// 【通電してから応答を返せるようになるまで 0.8秒ほどかかる】（実測。NOTES.md 参照）。
// M5StackChan.begin() が戻るのはその途中で、この間に現在角を問い合わせると
// 通信の失敗が「いま水平を向いている」という答えになって返る。それを出発点にして
// 動かすと、一度そこへガクッと落としてから動き出す。電源ボタンを押した手が
// 本体に触れているので、これが一番危ない。
//
// 止まっているときの isMoving() は、応答があれば false、無ければ通信失敗の -1 が
// そのまま「動いている」と読まれて true になる。これを応答の有無として使う。
void waitServoReady(uint32_t timeoutMs) {
  uint32_t start = millis();
  int quiet = 0;
  while (millis() - start < timeoutMs) {
    // 応答が返り始めた最初の1回は壊れた値が混じるので、2回続けて静かなことを見る
    quiet = M5StackChan.Motion.isMoving() ? 0 : quiet + 1;
    if (quiet >= 2) {
      Serial.printf("[neck] サーボの応答まで %lums\n", (unsigned long)(millis() - start));
      return;
    }
    delay(50);
  }
  Serial.println("[neck] サーボが応答しないまま待ち切った");
}

// その場で止める。正面には戻さない（横を向いたまま話を聞く）。
void neckStop() {
  neckBusy = false;
  M5StackChan.Motion.stop();
  scheduleGlance();
}

const NeckFrame* neckGestureFor(const char* emotion, size_t* count) {
  if (strcmp(emotion, "happy") == 0) {
    *count = sizeof(NECK_NOD) / sizeof(NECK_NOD[0]);
    return NECK_NOD;
  }
  if (strcmp(emotion, "doubt") == 0) {
    *count = sizeof(NECK_TILT) / sizeof(NECK_TILT[0]);
    return NECK_TILT;
  }
  *count = sizeof(NECK_FRONT) / sizeof(NECK_FRONT[0]);
  return NECK_FRONT;
}

// ふいっと横を見て、ながめて、そーっと戻る。向きも角度も間も毎回ばらす。
void startGlance() {
  int dir   = random(2) ? 1 : -1;
  int yaw   = dir * (int)random(200, 301);              // 20〜30度
  int pitch = NECK_HOME_PITCH + (int)random(-40, 51);   // 11〜20度
  NeckFrame frames[2] = {
    { yaw,           pitch,           350, (uint32_t)random(1200, 2200) },
    { NECK_HOME_YAW, NECK_HOME_PITCH, 200, 800 },
  };
  neckPlay(frames, 2);
}

// loop() から毎回呼ぶ。ここ以外から首を動かさない。
void updateNeck() {
  uint32_t now = millis();

  if (neckBusy) {
    if (now < neckNextMs) return;
    if (neckFrameIndex >= neckFrameCount) {
      neckBusy = false;
      scheduleGlance();
      return;
    }
    const NeckFrame& f = neckFrames[neckFrameIndex++];
    M5StackChan.Motion.move(f.yaw, f.pitch, f.speed);
    neckNextMs = now + f.hold;
    return;
  }

  // 録音中に動かすとサーボの音をマイクが拾い、喋り終わりの判定が狂う。
  // 考え中・喋り中も、勝手なよそ見はしない。
  if (micActive || chatInFlight) return;

  if (now < neckIdleAtMs) return;
  startGlance();
}

// ---- あっち向いてホイの、loop() 側 --------------------------------------------

const int LOOK_YAW   = 500;   // 50度
const int LOOK_PITCH = 450;   // 45度

bool openCamera() {
  camera_config_t c = {};
  c.pin_pwdn  = -1;
  c.pin_reset = -1;
  c.pin_xclk  = -1;              // CoreS3 はカメラ側に発振器がある
  // -1 にすると、M5Unified が初期化済みの I2C をカメラと共用する
  c.pin_sccb_sda  = -1;
  c.pin_sccb_scl  = -1;
  c.sccb_i2c_port = M5.In_I2C.getPort();
  c.pin_d7 = 47; c.pin_d6 = 48; c.pin_d5 = 16; c.pin_d4 = 15;
  c.pin_d3 = 42; c.pin_d2 = 41; c.pin_d1 = 40; c.pin_d0 = 39;
  c.pin_vsync = 46;
  c.pin_href  = 38;
  c.pin_pclk  = 45;
  c.xclk_freq_hz = 20000000;
  c.ledc_timer   = LEDC_TIMER_0;
  c.ledc_channel = LEDC_CHANNEL_0;
  c.pixel_format = PIXFORMAT_RGB565;
  c.frame_size   = FRAMESIZE_QVGA;
  c.fb_count     = 2;
  c.fb_location  = CAMERA_FB_IN_PSRAM;
  c.grab_mode    = CAMERA_GRAB_LATEST;

  uint32_t t0 = millis();
  esp_err_t err = esp_camera_init(&c);
  Serial.printf("[game] カメラを開く -> 0x%x (%lums)\n", err, (unsigned long)(millis() - t0));
  return err == ESP_OK;
}

// loop() から毎回呼ぶ。ワーカーから頼まれたことを行う。
void updateGame() {
  if (cameraRequest == CAMERA_OPEN) {
    cameraOpened  = openCamera();
    cameraRequest = CAMERA_IDLE;
  } else if (cameraRequest == CAMERA_CLOSE) {
    if (cameraOpened) esp_camera_deinit();
    cameraOpened  = false;
    cameraRequest = CAMERA_IDLE;
  }

  if (gameFace >= 0) {
    avatar.setExpression((Expression)gameFace);
    gameFace = -1;
  }

  int look = gameLook;
  if (look == LOOK_NONE) return;
  gameLook = LOOK_NONE;

  if (look == LOOK_FRONT) {
    neckPlay(NECK_FRONT, sizeof(NECK_FRONT) / sizeof(NECK_FRONT[0]));
    return;
  }

  int yaw   = NECK_HOME_YAW;
  int pitch = NECK_HOME_PITCH;
  int over  = 0;               // バネの補間は行き過ぎないので、勢いは自分で足す
  if (look == LOOK_UP) {
    pitch = LOOK_PITCH;
    over  = 70;
  } else {
    yaw = (look == LOOK_RIGHT) ? LOOK_YAW : -LOOK_YAW;
  }
  NeckFrame frames[2] = {
    { yaw + (yaw > 0 ? 60 : yaw < 0 ? -60 : 0), pitch + over, 1000, 170 },
    { yaw,                                      pitch,        700,  260 },
  };
  neckPlay(frames, 2);
}

// ---- 頭を撫でられたとき ---------------------------------------------------------
//
// 頭の静電センサー（Si12T）は【画面のタッチとは別のIC】で、前・中・後ろの3ゾーンを持つ。
// 「撫でられた」の判定はライブラリ側で済んでいるので、こちらは `wasSwiped()` を見るだけでいい。
//
// 反応はすべて本体の中で完結させる（サーバーには投げない）。
// 撫でてから喜ぶまでに数秒かかると、撫でたことと結びつかない。

const uint32_t PET_HAPPY_MS = 2500;   // 喜んだ顔でいる長さ

uint32_t pettedUntilMs = 0;   // この時刻まで喜んだ顔でいる

// 撫でられたときの音。
//
// **`tone()` の正弦波は、高くすると笛にしか聞こえない。** 小動物の鳴き声に
// 近づけるには、音程を短く曲げた波形を自分で作って鳴らすしかない。
//
// - 音程は 440Hz から上げて戻す。「きゅい」と鳴く形
// - **倍音を混ぜる。** 純音は電子音だが、倍音があると声っぽくなる
// - 全体で 0.14秒、音量も低め。**鳴ったと気づく前に終わるくらいでちょうどいい**

const uint32_t PET_CHIRP_RATE    = 16000;
const size_t   PET_CHIRP_SAMPLES = PET_CHIRP_RATE * 14 / 100;   // 0.14秒

// **playRaw はコピーせずポインタを持つ**ので、消えない場所に置く（約4.5KB）。
int16_t petChirp[PET_CHIRP_SAMPLES];

// setup() で一度だけ作る。
void buildPetChirp() {
  float phase = 0.0f;
  for (size_t i = 0; i < PET_CHIRP_SAMPLES; i++) {
    float t = (float)i / (float)PET_CHIRP_SAMPLES;   // 0→1

    // 前半で上がり、後半で少し下がる
    float freq = (t < 0.55f) ? 440.0f + (680.0f - 440.0f) * (t / 0.55f)
                             : 680.0f - (680.0f - 520.0f) * ((t - 0.55f) / 0.45f);
    phase += 2.0f * (float)M_PI * freq / (float)PET_CHIRP_RATE;

    float wave = sinf(phase) + 0.40f * sinf(phase * 2.0f) + 0.15f * sinf(phase * 3.0f);

    // 立ち上がりは速く、終わりはなめらかに消す（ブツッと切れないように）
    float env = (t < 0.08f) ? (t / 0.08f)
                            : powf(1.0f - (t - 0.08f) / 0.92f, 1.6f);

    petChirp[i] = (int16_t)(wave * env * 7200.0f);
  }
}

// loop() から毎回呼ぶ。首も表情もここで触る（ワーカーからは触らない）。
void updatePetting() {
  uint32_t now = millis();

  // 会話中（録音・問い合わせ・再生）は何もしない。録音中に首を動かすとサーボの音を
  // マイクが拾って喋り終わりの判定が狂うし、マイクを握っている間は音も鳴らせない。
  if (M5StackChan.TouchSensor.wasSwiped()) {
    Serial.println("[head] 撫でられた");
    if (!chatInFlight && !micActive && !speaking) {
      avatar.setExpression(Expression::Happy);
      pettedUntilMs = now + PET_HAPPY_MS;
      neckPlay(NECK_NOD, sizeof(NECK_NOD) / sizeof(NECK_NOD[0]));

      // チャンネル1（効果音）で鳴らす。鳴り終わるのを待たずに戻るので loop() は止まらない。
      M5.Speaker.playRaw(petChirp, PET_CHIRP_SAMPLES, PET_CHIRP_RATE, false, 1, 1);
    }
  }

  // 喜んだ顔から素に戻す。戻す前に話しかけられていたら、表情はそちらのものなので触らない。
  if (pettedUntilMs != 0 && now >= pettedUntilMs) {
    pettedUntilMs = 0;
    if (!chatInFlight && !speaking) avatar.setExpression(Expression::Neutral);
  }
}

// ---- 本体 -------------------------------------------------------------------

void setup() {
  auto cfg = M5.config();
  cfg.internal_spk = true;
  cfg.internal_mic = true;
  M5.begin(cfg);                 // CoreS3 を自動判別して画面・タッチ・電源を初期化

  M5.Speaker.setVolume(80);      // 0-255
  buildPetChirp();               // 撫でられたときの鳴き声を作っておく

  // 0 ならソフトの判定以前に、タッチデバイスを認識できていない
  Serial.printf("[touch] enabled=%d\n", (int)M5.Touch.isEnabled());

  // M5.begin() の後に張り直す。TxTimeout=0 も必須で、
  // 消すと PC がポートを開いていないとき loop() ごと固まる（CLAUDE.md 参照）。
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);

  // 首・ライトバー・頭のタッチを使えるようにする。
  //
  // M5StackChan.begin() は中で引数なしの M5.begin() を呼ぶが、M5Unified の begin() は
  // 2回目以降を自分で弾く。なので【先に M5.begin(cfg) を済ませておけば、こちらの設定が勝つ】。
  // 順番を逆にすると internal_spk / internal_mic が既定値で初期化され直す。
  //
  // ここでサーボに通電する。【通電してから応答を返すまで 0.8秒ほどかかる】ので、
  // begin() が戻った直後はまだ黙っている（この後 waitServoReady() で待つ）。
  // IO エキスパンダの起動待ちで 0.6〜1.9秒ほど止まる（NOTES.md 参照）。
  M5StackChan.begin();
  Serial.println("[boot] StackChan BSP ready.");

  // サーボが応答を返すまで待ってから動かす。待たずに動かすと、いまどこを向いて
  // いるか分からないまま動き出し、一度水平までガクッと落ちる。
  waitServoReady(3000);

  // 通電した位置は前回のままなので、まず基準の姿勢へ持っていく。
  // 起動直後に勢いよく動くと驚かれるので、ゆっくり。
  randomSeed(esp_random());          // よそ見の間や向きをばらすのに使う
  M5StackChan.Motion.move(NECK_HOME_YAW, NECK_HOME_PITCH, 200);
  scheduleGlance();

  M5.Display.setBrightness(120); // 0-255

  // SFっぽい見た目にするため、顔をシアンの線画にする。
  // init() の前に渡さないと、既定の白い顔が一瞬映る。
  // 吹き出しは前景が輪郭と文字、背景が塗りつぶしなので、黒地にシアンの縁取りになる。
  ColorPalette palette;
  palette.set(COLOR_PRIMARY, TFT_CYAN);
  palette.set(COLOR_BACKGROUND, TFT_BLACK);
  palette.set(COLOR_BALLOON_FOREGROUND, TFT_CYAN);
  palette.set(COLOR_BALLOON_BACKGROUND, TFT_BLACK);
  avatar.setColorPalette(palette);

  avatar.init();                 // 顔の描画が別スレッドで走り出す
  avatar.setSpeechFont(&fonts::efontJA_16);   // 既定フォントには日本語の字形が無い

  startSpeech("Wi-Fi探し中");

  // 録音バッファは PSRAM から取る。内蔵RAM（約210KB空き）には 960KB は入らない。
  recBuf = (int16_t*)heap_caps_malloc(RECORD_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
  if (recBuf == nullptr) {
    // platformio.ini の -DBOARD_HAS_PSRAM を疑う
    Serial.println("[boot] 録音バッファを確保できなかった");
  }

  if (connectWiFi(20000)) {
    Serial.printf("[wifi] connected. ip=%s rssi=%d\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
    syncTime(10000);
    avatar.setExpression(Expression::Neutral);   // 起動直後は素の顔でいる
    startSpeech("タップしてね");   // ステータスは1ページ（全角8文字）に収める

    // 起動チャイム。鳴ればスピーカーのハードは正常と確定できる。
    // tone() は鳴らし終わるのを待たずに戻るので、続けるには間を空ける。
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

  // スタック 8192 は HTTPClient に必要な目安。
  // 戻り値を必ず見ること。失敗に気づかないと、以後ずっと無言で固まる。
  BaseType_t ok = xTaskCreate(chatWorker, "chat", 8192, nullptr, 1, nullptr);
  if (ok != pdPASS) {
    Serial.println("[boot] chatWorker の作成に失敗");
    avatar.setExpression(Expression::Sad);
    startSpeech("準備に失敗した");
  }

  Serial.println("[boot] ready. tap the screen.");
}

// 【消さないこと】タッチICの固着を切り分けるのに要る（CLAUDE.md 参照）。
// touchSeen : ハードが指を見ている回数 / tapEvents : 押下として認識した回数
uint32_t touchSeen = 0;
uint32_t tapEvents = 0;

void loop() {
  M5.update();                   // ボタン・タッチの状態を読み直す。毎回必要
  M5StackChan.TouchSensor.update();   // 頭の静電センサー。画面のタッチとは別のICなので別に読む

  updateSpeech();                // セリフを少しずつ進める
  updateGame();                  // あっち向いてホイで頼まれたことをやる
  updateNeck();                  // 首の動きを1コマずつ進める
  updatePetting();               // 頭を撫でられたら喜ぶ

  // 通信タスクが音量から計算した値をそのまま渡す（自動の口アニメは無い）
  avatar.setMouthOpenRatio(mouthTarget);

  auto touch = M5.Touch.getDetail();
  if (touch.isPressed()) touchSeen++;
  if (touch.wasPressed()) tapEvents++;

  // 画面をタップしたら録音を始める。
  if (touch.wasPressed()) {
    if (WiFi.status() != WL_CONNECTED) {
      // ここで弾かないと「返事がこなかった」と出て、原因が分かりにくくなる
      Serial.println("[touch] Wi-Fi未接続なので無視");
      if (!micActive) M5.Speaker.tone(220, 150, 1);   // 低い音で「まだだよ」
      avatar.setExpression(Expression::Sleepy);
      startSpeech("まだまってね");
    } else if (recBuf == nullptr) {
      Serial.println("[touch] 録音バッファが無いので無視");
      avatar.setExpression(Expression::Sad);
      startSpeech("準備できてない");
    } else if (chatInFlight) {
      Serial.println("[touch] 返事待ちなので無視");   // 連打しても API は飛ばない
    } else {
      M5.Speaker.tone(1047, 60, 1);   // タップの手応え
      neckStop();                     // 横を向いたままでいい。動いたまま録ると音を拾う
      avatar.setExpression(Expression::Neutral);   // 聞いている間は素の顔でいる
      hideSpeech();                   // 「聞いている」はライトバーが出すので文字は消す
      startVoiceTurn();
    }
  }

  // 録音が始まったら首を止める。**タップ以外にも、返事に続けて聞き始める入口がある**ので、
  // タップ時だけでなくここでも止める。サーボの音を拾うと喋り終わりの判定が狂う。
  // 首を触るのは loop() だけに寄せてあるので、ワーカーからは呼ばない。
  static bool wasMicActive = false;
  if (!wasMicActive && micActive) {
    neckStop();
  }
  wasMicActive = micActive;

  // いま何をしているかはライトバーで出す（吹き出しは使わない）。
  // エラーの赤だけは、気づけるように数秒残す。
  if (millis() < errorUntilMs)  setStatus(Status::Error);
  else if (micActive)           setStatus(Status::Listening);
  else if (speaking || clipPlaying) setStatus(Status::Speaking);
  else if (chatInFlight)        setStatus(Status::Thinking);
  else                          setStatus(Status::Idle);

  // 保険。ワーカーが返ってこなくても、原因が何であれ操作可能な状態に戻す。
  if (chatInFlight && millis() - chatStartedMs > CHAT_TIMEOUT_MS) {
    Serial.println("[chat] タイムアウト。強制的に復帰する");
    chatInFlight = false;
    requestPending = false;
    // マイクはワーカーが握っているので、ここからは触らない（触ると壊れる）。
    // 表示だけ戻して、操作できる状態にする。
    avatar.setExpression(Expression::Sad);
    startSpeech("返事がこなかった");
    flashError();
  }

  // 声が出た瞬間に表情を変える。
  // 返事が届いた時点でやると、発声までの数秒が「表情だけ変わって黙っている」状態になる。
  if (speechStarted) {
    speechStarted = false;
    avatar.setExpression(emotionToExpression(emotionBuf));
    // 音・口・表情と同じ瞬間に首も動かす。感情が無いものは正面に戻るだけ
    // （よそ見の途中でタップされていると、横を向いたまま返事をしてしまうため）。
    size_t count = 0;
    const NeckFrame* gesture = neckGestureFor(emotionBuf, &count);
    neckPlay(gesture, count);
    hideSpeech();
  }

  if (replyFailed) {
    replyFailed = false;
    avatar.setExpression(Expression::Sad);
    startSpeech("サーバーがないよ");
    flashError();
  }

  // 喋り出しを拾えなかったとき。サーバーには投げていない。
  if (heardNothing) {
    heardNothing = false;
    avatar.setExpression(Expression::Doubt);
    startSpeech("きこえないよ");
  }

  // 声が出せなかったときは、せめて内容を読めるようにする
  if (ttsFailed) {
    ttsFailed = false;
    Serial.printf("[tts] 声にできなかった(%d)ので吹き出しに出す\n", ttsFailCode);
    avatar.setExpression(emotionToExpression(emotionBuf));   // 声が無くても表情は出す
    startSpeech(replyBuf);
  }

  // 1往復が終わったら正面に戻す。声が出せなかったときや返事が来なかったときも、
  // 横を向いたまま待機に入らないようにする。ジェスチャの途中なら邪魔しない。
  static bool wasInFlight = false;
  if (wasInFlight && !chatInFlight && !neckBusy) {
    neckPlay(NECK_FRONT, sizeof(NECK_FRONT) / sizeof(NECK_FRONT[0]));
  }
  wasInFlight = chatInFlight;

  // 喋り終わったら素の顔に戻す（表情を残したままだと不自然なため）
  static bool wasSpeaking = false;
  if (wasSpeaking && !speaking) {
    avatar.setExpression(Expression::Neutral);
  }
  wasSpeaking = speaking;

  // CoreS3 は起動直後のログを取りこぼすので、定期的に状態を出しておく。
  // internal= は内蔵RAMの空き。getFreeHeap() は PSRAM を含むので当てにならない。
  static uint32_t lastBeatMs = 0;
  if (millis() - lastBeatMs > 5000) {
    lastBeatMs = millis();
    Serial.printf("[beat] wifi=%d rssi=%d internal=%u touchSeen=%lu taps=%lu inflight=%d mic=%d\n",
                  WiFi.status(), WiFi.RSSI(),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned long)touchSeen, (unsigned long)tapEvents,
                  (int)chatInFlight, (int)micActive);
  }

  delay(10);                     // CPU を少し休ませる
}
