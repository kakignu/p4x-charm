#!/usr/bin/env python3
"""実機のシリアル出力を読む: serial_tail.py <port> <秒> [止める目印...]"""
import os, select, sys, termios, time
fd = os.open(sys.argv[1], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
a = termios.tcgetattr(fd); a[4] = a[5] = termios.B115200; a[3] &= ~(termios.ICANON | termios.ECHO); termios.tcsetattr(fd, termios.TCSANOW, a)
buf, end, marks = b"", time.time() + float(sys.argv[2]), [m.encode() for m in sys.argv[3:]]
while time.time() < end:
    if select.select([fd], [], [], 1)[0]:
        try: buf += os.read(fd, 4096)
        except OSError: pass
    if any(m in buf for m in marks):
        end = min(end, time.time() + 1.5); marks = []
print(buf.decode("utf-8", "replace"))
