"""COM ポートを一定時間読んで表示する。

CoreS3 は USB がチップ直結で、.NET の SerialPort だと取りこぼすことがあるため
pyserial で読む。開くときに DTR/RTS が動いて本体がリセットされるので、
起動直後のログも拾える。

使い方: python tools/readserial.py [秒数]
"""
import sys
import time

import serial
from serial.tools import list_ports

seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 15.0

ports = [p.device for p in list_ports.comports()]
if not ports:
    print("COM ポートが見つかりません")
    sys.exit(1)

port = ports[0]
print("port: %s  (%.0f 秒読みます)" % (port, seconds))
print("-" * 60)

ser = serial.Serial()
ser.port = port
ser.baudrate = 115200
ser.timeout = 0.2
# 開く前に立てておくと、USB-CDC 側が「ホストが繋がった」と認識して出力を始める
ser.dtr = True
ser.rts = False
ser.open()

data = bytearray()
end = time.time() + seconds
while time.time() < end:
    chunk = ser.read(4096)
    if chunk:
        data.extend(chunk)
ser.close()

if data:
    sys.stdout.write(data.decode("utf-8", "replace"))
else:
    print("(受信なし)")
print("-" * 60)
print("%d bytes" % len(data))
