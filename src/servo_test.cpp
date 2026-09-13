// ---------------------------------------------------------------
// サーボ動作確認  (env: servo-test)
//
// 公式ライブラリ StackChan-BSP で首が動くかどうかだけを切り分けるためのスケッチ。
// 画面をタッチすると home → 左 → 右 → home → 上 → 下 → home と順に動く。
//
//   書き込み : pio run -e servo-test -t upload
//   本番に戻す: pio run -t upload
//
// 角度の単位は 10 = 1度。
//   X（パン / 左右）: -1280 〜 1280   = -128° 〜 128°
//   Y（チルト / 上下）:     0 〜  900  =    0° 〜  90°
//   速度: 0 〜 1000
//
// 公式の注意: Y軸は 5〜90度 の範囲で使うこと。それ以外はサーボを痛める。
// ここでは安全側に倒して Y は 100〜800（10°〜80°）に留める。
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
