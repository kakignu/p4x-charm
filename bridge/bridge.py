#!/usr/bin/env python3
"""P4X Charm ブリッジ: CoreP4X と Claude Duet / ChatGPT Dots をつなぐ Mac 側の中継。

  CoreP4X ──WebSocket(LAN)── このブリッジ ──CDP── 専用 Chrome (claude.ai/duet, chatgpt.com)

- Duet も Dots も公開 API が無いので、専用 Chrome の Web 版を操作する
- 音声認識は Mac 上の Whisper (mlx-whisper)、読み上げは macOS の say。API キーは使わない
- エージェント側から届いた新着メッセージは通知として端末へ送る
"""
from __future__ import annotations

import argparse
import asyncio
import datetime
import json
import os
import re
import secrets
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
import wave
from pathlib import Path

from aiohttp import WSMsgType, web
from playwright.async_api import BrowserContext, Page, async_playwright

HOME = Path.home()
CONF_DIR = Path(os.environ.get("P4X_CHARM_HOME", HOME / ".p4x-charm"))
CONF_FILE = CONF_DIR / "config.json"
RATE = 16000          # 端末のマイク音声: 16kHz / 16bit / モノラル
TTS_RATE = 24000      # 読み上げ音声: 24kHz / 16bit / モノラル（chibi-tts の出力に合わせる）

# 画面の構成が変わったら ~/.p4x-charm/config.json の同じキーで上書きできる
DUET_ROWS_JS = r"""
() => [...document.querySelectorAll('[role=feed] [data-row-bubble]')].map((b, i) => {
  const row = b.closest('[data-row-id]');
  return {id: (row ? row.getAttribute('data-row-id') : '') + '#' + (b.getAttribute('aria-describedby') || ''),
          side: b.getAttribute('data-side') === 'agent' ? 'agent' : 'user',
          text: (b.innerText || '').trim()};
})
"""
DOTS_ROWS_JS = r"""
() => [...document.querySelectorAll('[data-message-author-role]')].map((m, i) => ({
  id: m.getAttribute('data-message-id') || ('i' + i),
  side: m.getAttribute('data-message-author-role') === 'assistant' ? 'agent' : 'user',
  text: ((m.querySelector('.markdown') || m).innerText || '').trim()}))
"""

DEFAULT_CONF = {
    "port": 8790,
    "host": "0.0.0.0",
    "chrome": {
        "binary": "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
        "profile_dir": "~/.ai-agent/chrome-profile",   # 専用プロファイル（ふだんの Chrome とは別。ここでログインしておく）
        "debug_port": 9333,
    },
    "default_agent": "duet",
    "agents": {
        "duet": {
            "label": "Claude Duet",
            "url": "https://claude.ai/duet",
            "exact_path": True,          # /duet/chan_… など別チャンネルのタブは使わない
            "input": ['textarea[data-cds="ChatComposerEditor"]'],
            "send": ['[data-testid="messages-composer"] button[aria-label*="送信"]',
                     '[data-testid="messages-composer"] button[aria-label*="Send"]'],
            "busy": ['[data-testid="messages-composer"] button[aria-label*="停止"]',
                     '[data-testid="messages-composer"] button[aria-label*="Stop"]'],
            "rows_js": DUET_ROWS_JS,
        },
        "dots": {
            "label": "ChatGPT Dots",
            "url": "https://chatgpt.com/",   # 自分の dot の会話 URL が分かったらここを書き換える
            "exact_path": False,
            "input": ['#prompt-textarea', 'div.ProseMirror[contenteditable="true"]', 'textarea'],
            "send": ['button[data-testid="send-button"]', 'button[aria-label*="送信"]'],
            "busy": ['button[data-testid="stop-button"]'],
            "login_marks": ['button:has-text("ログイン")', 'button:has-text("Log in")'],
            "rows_js": DOTS_ROWS_JS,
        },
    },
    "voice_prefix": "（キーチェーン型の音声端末から話しかけています。返事は話し言葉で、記号や箇条書きを使わず3文以内に。）\n",
    "memo_prompt": "以下は端末で録音した会議・メモの文字起こしです。要点、決まったこと、やることを短くまとめてください。"
                   "聞き取り間違いと思われる所は文脈で補ってかまいません。\n\n",
    "memo_dir": "~/Documents/P4X-Charm/メモ",
    "whisper_model": "mlx-community/whisper-large-v3-turbo",
    "language": "ja",
    "tts_engine": "chibi",                # chibi = chibi-tts / say = macOS 標準の声
    "chibi_voice": "mio",                 # mio / yamato
    "chibi_speed": 1.0,
    "models_dir": "~/.p4x-charm/models",  # chibi-tts-small / chibi-yomi-base / words.tsv を置く場所
    "tts_voice": "Kyoko",                 # say の声（chibi が読めない文のときの代役にも使う）
    "tts_rate_wpm": 190,
    "tts_max_chars": 400,
    "device_tts_max_chars": 120,          # 端末内で合成するとき（実時間の約 0.5 倍と遅いので短くする）
    "reply_stable_sec": 3.0,
    "reply_timeout_sec": 300,
    "poll_sec": 6,
    "presets": ["はい、進めて", "いいえ、やめて", "あとで確認する", "今の状況を教えて", "今日やることは？"],
}


def log(*a) -> None:
    print(time.strftime("%H:%M:%S"), *a, flush=True)


def deep_merge(base: dict, over: dict) -> dict:
    out = dict(base)
    for k, v in over.items():
        out[k] = deep_merge(base[k], v) if isinstance(v, dict) and isinstance(base.get(k), dict) else v
    return out


def load_conf() -> dict:
    CONF_DIR.mkdir(parents=True, exist_ok=True)
    user = json.loads(CONF_FILE.read_text(encoding="utf-8")) if CONF_FILE.exists() else {}
    if not user.get("token"):
        user["token"] = secrets.token_hex(12)
        CONF_FILE.write_text(json.dumps(user, ensure_ascii=False, indent=2), encoding="utf-8")
        os.chmod(CONF_FILE, 0o600)
    conf = deep_merge(DEFAULT_CONF, user)
    conf["chrome"]["profile_dir"] = os.path.expanduser(conf["chrome"]["profile_dir"])
    conf["memo_dir"] = os.path.expanduser(conf["memo_dir"])
    conf["models_dir"] = os.path.expanduser(conf["models_dir"])
    return conf


def lan_ip() -> str:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("192.0.2.1", 9))      # 実際には送信しない。既定経路の自分側アドレスを得るだけ
        return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        s.close()


# ====================================================================== 専用 Chrome
def chrome_running(port: int) -> bool:
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/json/version", timeout=1) as r:
            json.load(r)
        return True
    except Exception:
        return False


def launch_chrome(c: dict) -> None:
    port = c["debug_port"]
    if not chrome_running(port):
        os.makedirs(c["profile_dir"], exist_ok=True)
        subprocess.Popen([c["binary"], f"--remote-debugging-port={port}", "--remote-allow-origins=http://127.0.0.1",
                          f"--user-data-dir={c['profile_dir']}", "--no-first-run", "--no-default-browser-check"],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        for _ in range(60):
            if chrome_running(port):
                break
            time.sleep(0.5)
        else:
            raise RuntimeError(f"Chrome が debug port {port} で起動しませんでした")
    # タブが 0 枚だと CDP 接続を拒否されるので空タブを用意する
    with urllib.request.urlopen(f"http://127.0.0.1:{port}/json/list", timeout=3) as r:
        if not any(t.get("type") == "page" for t in json.load(r)):
            req = urllib.request.Request(f"http://127.0.0.1:{port}/json/new?about:blank", method="PUT")
            urllib.request.urlopen(req, timeout=5).close()
            time.sleep(0.5)


# ====================================================================== Web 版エージェント
class WebAgent:
    """Duet / Dots の会話画面 1 枚を受け持つ。行の増減を見て返事と新着を取り出す。"""

    def __init__(self, key: str, cfg: dict, conf: dict, ctx: BrowserContext):
        self.key, self.cfg, self.conf, self.ctx = key, cfg, conf, ctx
        self.page: Page | None = None
        self.ready = False
        self.seen: set[str] = set()
        self.pending: dict[str, str] = {}    # 新着候補（次の巡回でも同じ文面なら確定）
        self.lock = asyncio.Lock()

    def _mine(self, url: str) -> bool:
        base = self.cfg["url"]
        if self.cfg.get("exact_path"):
            return url.split("?")[0].split("#")[0].rstrip("/") == base.rstrip("/")
        return url.startswith(base)

    async def _first(self, kind: str):
        for sel in self.cfg.get(kind, []):
            loc = self.page.locator(sel).first
            try:
                if await loc.count() and await loc.is_visible():
                    return loc
            except Exception:
                pass
        return None

    async def ensure(self) -> bool:
        if self.page is None or self.page.is_closed():
            self.page = next((p for p in self.ctx.pages if self._mine(p.url)), None)
            if self.page is None:
                self.page = await self.ctx.new_page()
                try:
                    await self.page.goto(self.cfg["url"], wait_until="domcontentloaded", timeout=45000)
                except Exception as e:
                    log(f"[{self.key}] 開けませんでした: {e}")
            self.ready = False
        elif not self._mine(self.page.url):
            # 人が同じタブで別の画面へ移動していたら会話画面へ戻す
            try:
                await self.page.goto(self.cfg["url"], wait_until="domcontentloaded", timeout=45000)
            except Exception:
                pass
            self.ready = False
        was = self.ready
        ok = False
        for _ in range(1 if was else 16):
            if await self._first("input") is not None and await self._first("login_marks") is None:
                ok = True
                break
            await asyncio.sleep(0.5)
        if ok and not was:
            await asyncio.sleep(1.5)                       # 過去のメッセージの描画を待つ
            self.seen = {r["id"] for r in await self.rows()}
            self.pending.clear()
            log(f"[{self.key}] 準備完了（既存 {len(self.seen)} 行）")
        self.ready = ok
        return ok

    async def rows(self) -> list[dict]:
        try:
            return await self.page.evaluate(self.cfg["rows_js"])
        except Exception:
            return []

    async def send(self, text: str, on_partial=None) -> str:
        async with self.lock:
            if not await self.ensure():
                raise RuntimeError(f"{self.cfg['label']} にログインしていないか、入力欄が見つかりません")
            before = {r["id"] for r in await self.rows()}
            self.seen |= before
            box = await self._first("input")
            await box.click()
            await box.fill(text)
            await asyncio.sleep(0.3)
            await self.page.keyboard.press("Enter")
            await asyncio.sleep(1.0)
            left = (await box.input_value() if await box.evaluate("e => 'value' in e") else await box.inner_text()).strip()
            if left:                                       # Enter で送れない画面なら送信ボタンを押す
                btn = await self._first("send")
                if btn is None:
                    raise RuntimeError("送信できませんでした（送信ボタンが見つかりません）")
                await btn.click()
            start = since = time.time()
            last, rows = "", []
            while True:
                await asyncio.sleep(0.7)
                rows = await self.rows()
                new = [r["text"] for r in rows if r["side"] == "agent" and r["id"] not in before and r["text"]]
                cur = "\n\n".join(new)
                if cur != last:
                    last, since = cur, time.time()
                    if on_partial:
                        await on_partial(cur)
                elif cur and time.time() - since >= self.conf["reply_stable_sec"] and await self._first("busy") is None:
                    break
                if time.time() - start > self.conf["reply_timeout_sec"]:
                    break
            self.seen |= {r["id"] for r in rows}
            return last

    async def poll_new(self) -> list[str]:
        """自分から話しかけてきた新着メッセージ（文面が落ち着いたもの）を返す。"""
        if self.lock.locked() or self.page is None or self.page.is_closed():
            return []
        async with self.lock:
            if not await self.ensure():
                return []
            out, nxt = [], {}
            for r in await self.rows():
                if r["id"] in self.seen:
                    continue
                if r["side"] != "agent" or not r["text"]:
                    if r["side"] != "agent":
                        self.seen.add(r["id"])
                    continue
                if self.pending.get(r["id"]) == r["text"]:
                    out.append(r["text"])
                    self.seen.add(r["id"])
                else:
                    nxt[r["id"]] = r["text"]
            self.pending = nxt
            return out


# ====================================================================== 音声
_whisper = None


def transcribe(pcm: bytes, conf: dict) -> str:
    """16kHz/16bit/モノラルの PCM を文字にする（スレッドで呼ぶ）。"""
    n = len(pcm) // 2
    if n < RATE * 0.4:
        return ""
    step = max(1, n // 20000)
    samples = struct.unpack(f"<{n}h", pcm[: n * 2])[::step]
    rms = (sum(s * s for s in samples) / len(samples)) ** 0.5
    if rms < 120:                         # ほぼ無音。Whisper が定型文をでっち上げるのを防ぐ
        return ""
    global _whisper
    if _whisper is None:
        import mlx_whisper
        _whisper = mlx_whisper
    with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as f:
        path = f.name
    try:
        with wave.open(path, "wb") as w:
            w.setnchannels(1); w.setsampwidth(2); w.setframerate(RATE)
            w.writeframes(pcm)
        r = _whisper.transcribe(path, path_or_hf_repo=conf["whisper_model"], language=conf["language"],
                                condition_on_previous_text=False)
        return re.sub(r"\s+", " ", r.get("text", "")).strip()
    finally:
        os.unlink(path)


def speakable(text: str, limit: int) -> str:
    t = re.sub(r"```.*?```", "（コードは画面で確認してください）", text, flags=re.S)
    t = re.sub(r"\[([^\]]+)\]\([^)]+\)", r"\1", t)
    t = re.sub(r"https?://\S+", "", t)
    t = re.sub(r"[*_`#>|]", "", t)
    t = re.sub(r"\n{2,}", "。\n", t).strip()
    if len(t) > limit:
        cut = max(t.rfind("。", 0, limit), t.rfind("\n", 0, limit))
        t = t[: cut + 1 if cut > limit // 2 else limit] + " 続きは画面で確認してください。"
    return t


def short_sentences(text: str, longest: int = 40) -> str:
    """端末内合成向けに、長い文を読点で切って句点に変える。
    端末は 1 文ぶんの作業メモリが声 1 秒あたり約 1 MB 要り、50 字を超える文は途中で足りなくなる（実機計測 2026-12-26）。"""
    out = []
    for part in re.split(r"(?<=[。！？!?\n])", text):
        while len(part) > longest:
            marks = [i for i, c in enumerate(part[:-1]) if c in "、,，"]
            if not marks:
                out.append(part[:longest] + "。")
                part = part[longest:]
                continue
            cut = min(marks, key=lambda i: abs(i - min(len(part) // 2, longest - 1)))
            out.append(part[:cut] + "。")
            part = part[cut + 1:]
        out.append(part)
    return "".join(out)


_chibi = None
_chibi_lock = threading.Lock()


def chibi_speak(text: str, conf: dict) -> bytes:
    """chibi-tts で合成する（スレッドで呼ぶ）。読みとアクセントは chibi-yomi が決める。"""
    global _chibi
    with _chibi_lock:
        if _chibi is None:
            from chibi_tts.infer import load, speak
            from chibi_tts.text import reader
            m = Path(conf["models_dir"])
            _chibi = (load(m / "chibi-tts-small"), reader(m / "chibi-yomi-base", m / "words.tsv"), speak)
        model, yomi, speak = _chibi
        if model.config.sample_rate != TTS_RATE:
            raise RuntimeError(f"モデルの出力が {model.config.sample_rate}Hz です")
        wave, _ = speak(model, yomi, text, conf["chibi_voice"], speed=conf["chibi_speed"])
        return (wave.clamp(-1, 1) * 32767).short().numpy().tobytes()


async def say_speak(text: str, conf: dict) -> bytes:
    with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as f:
        path = f.name
    try:
        p = await asyncio.create_subprocess_exec(
            "say", "-v", conf["tts_voice"], "-r", str(conf["tts_rate_wpm"]), "-o", path,
            f"--data-format=LEI16@{TTS_RATE}", text, stderr=asyncio.subprocess.DEVNULL)
        await p.wait()
        with wave.open(path, "rb") as w:
            return w.readframes(w.getnframes())
    finally:
        if os.path.exists(path):
            os.unlink(path)


async def tts(text: str, conf: dict) -> bytes:
    """読み上げ音声 (TTS_RATE / 16bit / モノラル)。chibi-tts が使えなければ say で代用する。"""
    text = speakable(text, conf["tts_max_chars"])
    if not text:
        return b""
    if conf["tts_engine"] == "chibi":
        try:
            return await asyncio.to_thread(chibi_speak, text, conf)
        except Exception as e:
            log(f"chibi-tts で読めなかったので say に切り替え: {e!r}")
    try:
        return await say_speak(text, conf)
    except Exception as e:
        log("読み上げに失敗:", e)
        return b""


# ====================================================================== 端末との通信
class Hub:
    def __init__(self, conf: dict):
        self.conf = conf
        self.agents: dict[str, WebAgent] = {}
        self.devices: set["Device"] = set()
        self.stt_lock = asyncio.Lock()

    def agent_list(self) -> list[dict]:
        return [{"key": k, "label": a.cfg["label"], "ready": a.ready} for k, a in self.agents.items()]

    async def start_browser(self, pw) -> None:
        await asyncio.to_thread(launch_chrome, self.conf["chrome"])
        browser = await pw.chromium.connect_over_cdp(f"http://127.0.0.1:{self.conf['chrome']['debug_port']}")
        ctx = browser.contexts[0] if browser.contexts else await browser.new_context()
        for key, cfg in self.conf["agents"].items():
            self.agents[key] = WebAgent(key, cfg, self.conf, ctx)
        for a in self.agents.values():
            try:
                async with a.lock:
                    ok = await a.ensure()
                if not ok:
                    log(f"[{a.key}] 未ログイン、または入力欄なし → 専用 Chrome で {a.cfg['url']} にログインしてください")
            except Exception as e:
                log(f"[{a.key}] 準備に失敗: {e}")

    async def poll_loop(self) -> None:
        while True:
            await asyncio.sleep(self.conf["poll_sec"])
            for a in self.agents.values():
                try:
                    was = a.ready
                    for text in await a.poll_new():
                        log(f"[{a.key}] 新着: {text[:60]!r}")
                        for d in list(self.devices):
                            await d.send({"t": "notify", "agent": a.key, "text": text})
                    if a.ready != was:
                        for d in list(self.devices):
                            await d.send({"t": "agents", "agents": self.agent_list()})
                except Exception as e:
                    log(f"[{a.key}] 巡回エラー: {e}")


class Device:
    def __init__(self, hub: Hub, ws: web.WebSocketResponse):
        self.hub, self.ws, self.conf = hub, ws, hub.conf
        self.agent = hub.conf["default_agent"]
        self.rec: bytearray | None = None
        self.mode = "ask"
        self.task: asyncio.Task | None = None
        self.last_text = ""               # 「もう一度読む」用
        self.authed = False
        self.local_tts = False            # True なら音声は送らず、文章を渡して端末内で合成させる

    async def send(self, obj: dict) -> None:
        if not self.ws.closed:
            try:
                if isinstance(obj.get("text"), str) and len(obj["text"]) > 2500:
                    obj = {**obj, "text": obj["text"][:2500] + "…"}     # 端末の受信上限 (15KB) に収める
                await self.ws.send_str(json.dumps(obj, ensure_ascii=False))
            except Exception:
                pass

    async def state(self, s: str, note: str = "") -> None:
        await self.send({"t": "state", "s": s, "agent": self.agent, "note": note})

    async def play(self, text: str) -> None:
        if self.local_tts:
            spoken = short_sentences(speakable(text, self.conf["device_tts_max_chars"]))
            if spoken:
                await self.send({"t": "say", "text": spoken})
            else:
                await self.state("idle")
            return
        pcm = await tts(text, self.conf)
        if not pcm or self.ws.closed:
            await self.state("idle")
            return
        await self.send({"t": "audio_start", "rate": TTS_RATE, "bytes": len(pcm)})
        for i in range(0, len(pcm), 4096):
            await self.ws.send_bytes(pcm[i:i + 4096])
        await self.send({"t": "audio_end"})    # 端末は再生し終えたら自分で待機表示に戻る

    async def ask(self, text: str, voice: bool, speak: bool = True) -> None:
        agent = self.hub.agents[self.agent]
        await self.state("thinking")
        last_push = 0.0

        async def partial(cur: str) -> None:
            nonlocal last_push
            if time.time() - last_push > 1.0:
                last_push = time.time()
                await self.send({"t": "reply", "agent": agent.key, "text": cur, "partial": True})

        try:
            reply = await agent.send((self.conf["voice_prefix"] if voice else "") + text, partial)
        except Exception as e:
            log(f"[{agent.key}] 送信エラー: {e}")
            await self.send({"t": "agents", "agents": self.hub.agent_list()})
            await self.state("error", str(e)[:80])
            return
        if not reply:
            await self.state("error", "返事が届きませんでした")
            return
        self.last_text = reply
        log(f"[{agent.key}] 返事: {reply[:60]!r}")
        await self.send({"t": "reply", "agent": agent.key, "text": reply, "partial": False})
        if speak:
            await self.state("speaking")
            await self.play(reply)
        else:
            await self.state("idle")

    async def utterance(self, pcm: bytes, mode: str) -> None:
        await self.state("transcribing")
        async with self.hub.stt_lock:
            text = await asyncio.to_thread(transcribe, pcm, self.conf)
        log(f"聞き取り({mode}, {len(pcm) / 2 / RATE:.1f}秒): {text[:60]!r}")
        if not text:
            await self.state("error", "聞き取れませんでした")
            return
        if mode == "memo":
            now = datetime.datetime.now()
            d = Path(self.conf["memo_dir"]); d.mkdir(parents=True, exist_ok=True)
            f = d / f"{now:%Y-%m-%d_%H%M}.md"
            f.write_text(f"# メモ {now:%Y-%m-%d %H:%M}\n\n## 文字起こし\n\n{text}\n", encoding="utf-8")
            await self.send({"t": "heard", "text": text[:300], "memo": f.name})
            await self.ask(self.conf["memo_prompt"] + text, voice=False, speak=False)
            if self.last_text:
                with f.open("a", encoding="utf-8") as fh:
                    fh.write(f"\n## {self.hub.agents[self.agent].cfg['label']} のまとめ\n\n{self.last_text}\n")
            return
        await self.send({"t": "heard", "text": text})
        await self.ask(text, voice=True)

    def spawn(self, coro) -> None:
        if self.task and not self.task.done():
            self.task.cancel()
        self.task = asyncio.create_task(self._guard(coro))

    async def _guard(self, coro) -> None:
        try:
            await coro
        except asyncio.CancelledError:
            pass
        except Exception as e:
            log("処理エラー:", repr(e))
            await self.state("error", str(e)[:80])

    async def on_json(self, m: dict) -> bool:
        t = m.get("t")
        if t == "hello":
            if not secrets.compare_digest(str(m.get("token", "")), self.conf["token"]):
                await self.send({"t": "error", "msg": "token"})
                return False
            self.authed = True
            self.hub.devices.add(self)
            await self.send({"t": "hello", "agent": self.agent, "agents": self.hub.agent_list(),
                             "presets": self.conf["presets"]})
            await self.state("idle")
            return True
        if not self.authed:
            return False
        if t == "switch" and m.get("agent") in self.hub.agents:
            self.agent = m["agent"]
            await self.send({"t": "agents", "agents": self.hub.agent_list()})
            await self.state("idle")
        elif t == "tts":
            self.local_tts = m.get("mode") == "device"
            log("読み上げの合成場所:", "端末" if self.local_tts else "Mac")
        elif t == "ptt_start":
            if self.task and not self.task.done():
                self.task.cancel()
            self.mode = "memo" if m.get("mode") == "memo" else "ask"
            self.rec = bytearray()
            await self.state("listening", self.mode)
        elif t == "ptt_end":
            pcm, self.rec = bytes(self.rec or b""), None
            self.spawn(self.utterance(pcm, self.mode))
        elif t == "text" and m.get("text"):
            self.spawn(self.ask(str(m["text"])[:2000], voice=True, speak=bool(m.get("speak", True))))
        elif t == "speak":
            text = str(m.get("text") or self.last_text)
            if text:
                self.last_text = text

                async def again():
                    await self.state("speaking")
                    await self.play(text)
                self.spawn(again())
        elif t == "cancel":
            self.rec = None
            if self.task and not self.task.done():
                self.task.cancel()
            await self.state("idle")
        return True

    def on_audio(self, data: bytes) -> None:
        if self.rec is None:
            return
        limit = (3600 if self.mode == "memo" else 90) * RATE * 2
        if len(self.rec) < limit:
            self.rec.extend(data)


async def ws_handler(request: web.Request) -> web.WebSocketResponse:
    hub: Hub = request.app["hub"]
    ws = web.WebSocketResponse(heartbeat=25, max_msg_size=1 << 20)
    await ws.prepare(request)
    dev = Device(hub, ws)
    log("端末が接続:", request.remote)
    try:
        async for msg in ws:
            if msg.type == WSMsgType.TEXT:
                try:
                    if not await dev.on_json(json.loads(msg.data)):
                        break
                except json.JSONDecodeError:
                    pass
            elif msg.type == WSMsgType.BINARY and dev.authed:
                dev.on_audio(msg.data)
    finally:
        hub.devices.discard(dev)
        if dev.task and not dev.task.done():
            dev.task.cancel()
        log("端末が切断:", request.remote)
    return ws


async def say_handler(request: web.Request) -> web.Response:
    """つながっている端末に文章を読み上げさせる（動作確認用。この Mac からのみ）。"""
    hub: Hub = request.app["hub"]
    body = await request.json()
    if request.remote not in ("127.0.0.1", "::1") or not secrets.compare_digest(str(body.get("token", "")), hub.conf["token"]):
        return web.json_response({"ok": False}, status=403)
    text = str(body.get("text", ""))[:1000]
    if body.get("shot"):                  # 説明書き用: 端末に場面を描かせ、画面の中身をシリアルに出させる
        for d in list(hub.devices):
            await d.send({"t": "shot", "scene": str(body["shot"])})
        return web.json_response({"ok": True, "devices": len(hub.devices)})
    for d in list(hub.devices):
        if body.get("mic"):               # 録音直後の再生を再現する（端末が 1 秒だけ録音状態になる）
            await d.send({"t": "mictest"})
            await asyncio.sleep(1.6)
        d.last_text = text
        await d.send({"t": "reply", "agent": d.agent, "text": text, "partial": False})

        async def run(d=d):
            await d.state("speaking")
            await d.play(text)
        d.spawn(run())
    return web.json_response({"ok": True, "devices": len(hub.devices)})


async def serve(conf: dict) -> None:
    hub = Hub(conf)
    app = web.Application()
    app["hub"] = hub
    app.router.add_get("/ws", ws_handler)
    app.router.add_post("/say", say_handler)
    app.router.add_get("/health", lambda r: web.json_response({"ok": True, "agents": hub.agent_list()}))
    async with async_playwright() as pw:
        await hub.start_browser(pw)
        runner = web.AppRunner(app)
        await runner.setup()
        await web.TCPSite(runner, conf["host"], conf["port"]).start()
        # 端末が IP を知らなくても見つけられるよう Bonjour で告知する
        mdns = subprocess.Popen(["dns-sd", "-R", "P4X Charm Bridge", "_p4xcharm._tcp", "local", str(conf["port"])],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        log(f"待ち受け ws://{lan_ip()}:{conf['port']}/ws  （トークンは `charm token` で表示）")
        for a in hub.agent_list():
            log(f"  {a['label']}: {'OK' if a['ready'] else '未ログイン'}")
        try:
            await hub.poll_loop()
        finally:
            mdns.terminate()
            await runner.cleanup()


async def doctor(conf: dict) -> int:
    bad = 0
    print(f"設定: {CONF_FILE}")
    print(f"Mac の LAN アドレス: {lan_ip()}  ポート: {conf['port']}")
    try:
        import mlx_whisper  # noqa: F401
        print("音声認識 (mlx-whisper): OK  モデル:", conf["whisper_model"])
    except Exception as e:
        bad += 1; print("音声認識: NG", e)
    pcm = await tts("テスト", conf)
    print(f"読み上げ ({conf['tts_engine']}):", f"OK {len(pcm) / 2 / TTS_RATE:.1f}秒" if pcm else "NG"); bad += 0 if pcm else 1
    async with async_playwright() as pw:
        hub = Hub(conf)
        await hub.start_browser(pw)
        for a in hub.agent_list():
            print(f"{a['label']}:", "OK" if a["ready"] else f"未ログイン → 専用 Chrome で {conf['agents'][a['key']]['url']} にログイン")
            bad += 0 if a["ready"] else 1
    return 1 if bad else 0


def main() -> None:
    ap = argparse.ArgumentParser(description="P4X Charm ブリッジ")
    ap.add_argument("cmd", nargs="?", default="serve", choices=["serve", "doctor", "token", "login", "say"])
    ap.add_argument("text", nargs="?", default="こんにちは。聞こえていますか？")
    args = ap.parse_args()
    conf = load_conf()
    if args.cmd == "token":
        print(f'#define BRIDGE_HOST  "{lan_ip()}"   // 空文字にすると Bonjour で自動検出')
        print(f"#define BRIDGE_PORT  {conf['port']}")
        print(f'#define BRIDGE_TOKEN "{conf["token"]}"')
    elif args.cmd == "login":
        launch_chrome(conf["chrome"])
        port = conf["chrome"]["debug_port"]
        for a in conf["agents"].values():
            req = urllib.request.Request(f"http://127.0.0.1:{port}/json/new?{a['url']}", method="PUT")
            urllib.request.urlopen(req, timeout=5).close()
        print("専用 Chrome に Duet と ChatGPT のタブを開きました。ログインしてから `charm doctor` で確認してください。")
    elif args.cmd == "say":
        req = urllib.request.Request(f"http://127.0.0.1:{conf['port']}/say", method="POST",
                                     data=json.dumps({"token": conf["token"], "text": args.text, "mic": bool(os.environ.get("CHARM_MIC")),
                                                      "shot": os.environ.get("CHARM_SHOT", "")}).encode(),
                                     headers={"Content-Type": "application/json"})
        print(urllib.request.urlopen(req, timeout=10).read().decode())
    elif args.cmd == "doctor":
        sys.exit(asyncio.run(doctor(conf)))
    else:
        try:
            asyncio.run(serve(conf))
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
