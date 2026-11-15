# あっち向いてホイの判定係。JPEG を1枚受け取り、人差し指の向きを返す。
#
# server/game.js が起動し、127.0.0.1 でだけ待ち受ける（外からは呼べない）。
# Gemini だと1秒前後かかる判定が、手の関節だけを見る専用モデルなら 30ms で済む。
# 実測と、しきい値を決めた経緯は NOTES.md 参照。

import json
import math
import os
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from threading import Lock

import cv2
import mediapipe as mp
import numpy as np
from mediapipe.tasks.python import BaseOptions
from mediapipe.tasks.python.vision import HandLandmarker, HandLandmarkerOptions, RunningMode

PORT = 8765
MODEL_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "hand_landmarker.task")

# 指の長さ / 手のひらの長さ。これ未満はカメラの方を向いていて、向きが決められない。
MIN_FINGER_RATIO = 0.6

# 指先が第二関節より、手首からこの倍率以上遠ければ「伸びている」とみなす。
EXTENDED_RATIO = 1.1

# 座標は幅・高さでそれぞれ 0〜1 に正規化されているので、4:3 の比率に戻してから比べる。
ASPECT = 4 / 3

detector = HandLandmarker.create_from_options(HandLandmarkerOptions(
    base_options=BaseOptions(model_asset_path=MODEL_PATH),
    running_mode=RunningMode.IMAGE,
    num_hands=1,
    # 合格ラインは既定（0.5）のまま。**上げると、右手で自分の右を指したとき
    # （手が真横を向く形）を落とす。** 手以外の物は is_pointing() の形の確認で弾く。
))
detector_lock = Lock()


def distance_from_wrist(landmarks, i):
    return math.hypot((landmarks[i].x - landmarks[0].x) * ASPECT, landmarks[i].y - landmarks[0].y)


def is_pointing(landmarks):
    """人差し指だけが伸びているか。親指は人によって形が違うので見ない。"""
    def extended(tip, pip):
        return distance_from_wrist(landmarks, tip) > distance_from_wrist(landmarks, pip) * EXTENDED_RATIO

    return extended(8, 6) and not (extended(12, 10) or extended(16, 14) or extended(20, 18))


def direction(landmarks):
    """写真の中での向き（up / down / left / right）。決められなければ none。"""
    if not is_pointing(landmarks):
        return "none"

    dx = (landmarks[8].x - landmarks[5].x) * ASPECT
    dy = landmarks[8].y - landmarks[5].y
    palm_x = (landmarks[9].x - landmarks[0].x) * ASPECT
    palm_y = landmarks[9].y - landmarks[0].y
    if math.hypot(dx, dy) < math.hypot(palm_x, palm_y) * MIN_FINGER_RATIO:
        return "none"

    if abs(dx) > abs(dy):
        return "left" if dx < 0 else "right"
    return "up" if dy < 0 else "down"


def judge(jpeg):
    bgr = cv2.imdecode(np.frombuffer(jpeg, np.uint8), cv2.IMREAD_COLOR)
    if bgr is None:
        return "none"
    image = mp.Image(image_format=mp.ImageFormat.SRGB, data=cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB))
    with detector_lock:
        result = detector.detect(image)
    return direction(result.hand_landmarks[0]) if result.hand_landmarks else "none"


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        jpeg = self.rfile.read(int(self.headers["Content-Length"]))
        body = json.dumps({"dir": judge(jpeg)}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


# 1接続ずつ処理すると、開きっぱなしの接続ひとつで全体が止まる
ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
