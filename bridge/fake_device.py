#!/usr/bin/env python3
"""CoreP4X の代わりにブリッジへつなぐ確認用クライアント。

  fake_device.py --text "今日の予定は？"            文字で質問
  fake_device.py --say  "今日の予定は？"            say で作った音声を端末のマイク音声として送る
  fake_device.py --say "…" --memo                   メモ録音として送る
  fake_device.py --listen 60                        新着通知を待つだけ
"""
import argparse
import asyncio
import json
import os
import subprocess
import sys
import tempfile
import wave

import aiohttp

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bridge import RATE, TTS_RATE, load_conf  # noqa: E402


async def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--agent", default=None)
    ap.add_argument("--text")
    ap.add_argument("--say")
    ap.add_argument("--memo", action="store_true")
    ap.add_argument("--listen", type=float, default=0)
    ap.add_argument("--out", default=None, help="受け取った読み上げ音声の保存先 wav")
    a = ap.parse_args()
    conf = load_conf()
    got_audio = bytearray()
    async with aiohttp.ClientSession() as s, s.ws_connect(f"http://127.0.0.1:{conf['port']}/ws") as ws:
        await ws.send_json({"t": "hello", "token": conf["token"]})
        if a.agent:
            await ws.send_json({"t": "switch", "agent": a.agent})
        if a.text:
            await ws.send_json({"t": "text", "text": a.text})
        elif a.say:
            path = tempfile.mktemp(suffix=".wav")
            subprocess.run(["say", "-v", "Kyoko", "-o", path, f"--data-format=LEI16@{RATE}", a.say], check=True)
            with wave.open(path, "rb") as w:
                pcm = w.readframes(w.getnframes())
            os.unlink(path)
            await ws.send_json({"t": "ptt_start", "mode": "memo" if a.memo else "ask"})
            for i in range(0, len(pcm), 1024):
                await ws.send_bytes(pcm[i:i + 1024])
            await ws.send_json({"t": "ptt_end"})
        busy = bool(a.text or a.say)
        end = asyncio.get_event_loop().time() + (a.listen or 600)
        while asyncio.get_event_loop().time() < end:
            try:
                msg = await ws.receive(timeout=1.0)
            except asyncio.TimeoutError:
                continue
            if msg.type == aiohttp.WSMsgType.BINARY:
                got_audio.extend(msg.data)
                continue
            if msg.type != aiohttp.WSMsgType.TEXT:
                break
            m = json.loads(msg.data)
            if m.get("t") == "reply" and m.get("partial"):
                print(f"  …{len(m['text'])}文字", flush=True)
                continue
            print(json.dumps(m, ensure_ascii=False)[:400], flush=True)
            if busy and (m.get("t") == "audio_end" or (m.get("t") == "state" and m.get("s") in ("error",))
                         or (m.get("t") == "state" and m.get("s") == "idle" and a.memo and got_reply(m))):
                break
            if busy and a.memo and m.get("t") == "reply" and not m.get("partial"):
                break
    if got_audio:
        print(f"読み上げ音声 {len(got_audio) / 2 / TTS_RATE:.1f} 秒を受信")
        if a.out:
            with wave.open(a.out, "wb") as w:
                w.setnchannels(1); w.setsampwidth(2); w.setframerate(TTS_RATE)
                w.writeframes(bytes(got_audio))


def got_reply(_m) -> bool:
    return False


if __name__ == "__main__":
    asyncio.run(main())
