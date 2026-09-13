// ---------------------------------------------------------------
// サーボ動作確認  (env: servo-test)
//
// 公式ライブラリ StackChan-BSP を使った版。
//
// ここに至るまでの経緯:
//   1. PWM サーボだと思って G1/G2 を叩く              → 動かない
//   2. 外部ポート8ピンを総当たり                       → 全滅
//   3. ボード ID を表示させたら board_M5StackChan(27)  → 公式製品と判明
//   4. 公式ドキュメントでサーボが SCS0009（シリアル）と判明
//   5. 生の SCS プロトコルで Ping 総当たり             → 全滅
//   6. 公式に M5StackChan ライブラリがあると判明       → ここ
//
// つまり自前で UART を叩く必要はなく、公式ライブラリを使えばよかった。
//
// 角度の単位は 10 = 1度。
//   X（パン / 左右）: -1280 〜 1280   = -128° 〜 128°
//   Y（チルト / 上下）:     0 〜  900  =    0° 〜  90°
//   速度: 0 〜 1000
//
// 公式の注意: Y軸は 5〜90度 の範囲で使うこと。それ以外はサーボを痛める。
// ここでは安全side に倒して Y は 100〜800（10°〜80°）に留める。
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
