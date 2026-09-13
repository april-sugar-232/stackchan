// ---------------------------------------------------------------
// サーボ動作確認  (env: servo-test)
//
// 首が動くかどうかだけを切り分けるためのスケッチ。
// 画面をタッチすると home → 左 → 右 → home → 上 → 下 → home と順に動く。
//
// 角度の単位は 10 = 1度。X（左右）は -1280〜1280、Y（上下）は 0〜900。
// ただし Y は 5〜90度 の範囲で使うこと（それ以外はサーボを痛める）。
// ここでは安全側に倒して 100〜800（10°〜80°）に留める。
// ---------------------------------------------------------------

#include <Arduino.h>
#include <M5StackChan.h>

const int SPEED = 300;   // ゆっくりめ

void say(const char* msg) {
    M5StackChan.Display().printf("> %s\n", msg);
    Serial.printf("> %s\n", msg);
}

void setup()
{
    M5StackChan.begin();

    // begin() の後に張り直す。TxTimeout=0 も必須で、これが無いと PC が
    // ポートを開いていないとき Serial.printf() が返らず、最初の表示のまま
    // 固まる。そうなると USB CDC がリセット要求に応えず、書き込みもできなくなる。
    Serial.begin(115200);
    Serial.setTxTimeoutMs(0);

    auto& d = M5StackChan.Display();
    d.setTextSize(2);
    d.setTextScroll(true);
    d.setTextColor(TFT_YELLOW);
    d.printf("> Touch screen to start\n");
    d.setTextColor(TFT_GREENYELLOW);

    Serial.println("[boot] StackChan BSP ready.");
}

void loop()
{
    M5StackChan.update();

    if (M5StackChan.TouchSensor.wasPressed()) {
        delay(200);

        M5StackChan.Motion.goHome();
        say("home");
        delay(1500);

        // --- X軸（パン / 左右） ---
        M5StackChan.Motion.moveX(600, SPEED);
        say("turn LEFT");
        delay(1500);

        M5StackChan.Motion.moveX(-600, SPEED);
        say("turn RIGHT");
        delay(1500);

        M5StackChan.Motion.goHome();
        say("home");
        delay(1500);

        // --- Y軸（チルト / 上下） ---
        M5StackChan.Motion.moveY(800, SPEED);
        say("look UP");
        delay(1500);

        M5StackChan.Motion.moveY(100, SPEED);
        say("look DOWN");
        delay(1500);

        M5StackChan.Motion.goHome();
        say("home");
        delay(1500);

        auto& d = M5StackChan.Display();
        d.setTextColor(TFT_YELLOW);
        d.printf("> done. touch again\n");
        d.setTextColor(TFT_GREENYELLOW);
    }

    delay(100);
}
