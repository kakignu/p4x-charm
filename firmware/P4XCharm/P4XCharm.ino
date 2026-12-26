// P4X Charm — M5Stack CoreP4X を Claude Duet / ChatGPT Dots の「キーチェーン端末」にする
//
//   CoreP4X ──Wi-Fi(C6 アドオン)──WebSocket── Mac のブリッジ (bridge/bridge.py)
//
// 端末側はマイク音声を送り、返事の文字と読み上げ音声を受け取るだけ。
// 音声認識・エージェント操作・読み上げはすべて Mac 側で行う。
//
// ボード : M5Stack Board Manager 3.3.10 以降の「M5CoreP4X」
// ライブラリ: M5Unified / M5GFX 0.3.1 以降, WebSockets (Links2004), ArduinoJson 7
#include <M5Unified.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <vector>
#include <esp_partition.h>
#include <esp_heap_caps.h>
#include <esp_task_wdt.h>
#include <esp_pthread.h>
#include <chibi_p4x.h>          // 端末内で動く chibi-tts（firmware/ChibiP4X）
#include "secrets.h"

// ---------------------------------------------------------------- 定数
static constexpr int      W = 480, H = 480;
static constexpr uint32_t RATE = 16000;            // マイク音声: 16kHz/16bit/モノラル
static constexpr size_t   MIC_N = 512;             // 1 回に録るサンプル数 (32ms)
static constexpr size_t   PLAY_MAX = 24000 * 60;   // 読み上げ (24kHz) を最長 60 秒ぶん貯められる
static constexpr uint32_t ASK_LIMIT_MS = 60000;    // 質問の録音は 60 秒で自動終了
static constexpr uint32_t DIM_AFTER_MS = 30000;

static const lgfx::IFont* F_S = &fonts::lgfxJapanGothic_20;
static const lgfx::IFont* F_M = &fonts::lgfxJapanGothic_24;
static const lgfx::IFont* F_L = &fonts::lgfxJapanGothic_32;

enum State { ST_OFFLINE, ST_IDLE, ST_LISTEN, ST_TRANSCRIBE, ST_THINK, ST_SPEAK, ST_ERROR };
enum Screen { SC_MAIN, SC_VIEW, SC_PRESET };
enum Audio { AU_NONE, AU_MIC, AU_SPK };

struct Agent { String key, label; bool ready; };

// ---------------------------------------------------------------- 状態
static M5Canvas cv(&M5.Display);
static WebSocketsClient ws;
static Preferences prefs;

static State  state = ST_OFFLINE;
static Screen screen = SC_MAIN;
static Audio  audio = AU_NONE;
static bool   wsUp = false, helloOk = false;
static String note;                    // 状態の補足（エラー文など）
static std::vector<Agent> agents;
static int    agentIdx = 0;
static std::vector<String> presets;

static String heard, reply, notifText; // 聞き取った文 / 返事 / エージェントからの新着
static bool   replyPartial = false, hasNotif = false;
static String viewTitle;
static std::vector<String> viewLines;
static int    viewScroll = 0;

static int16_t  micBuf[4][MIC_N];
static int      micIdx = 0;
static uint32_t micCount = 0;
static bool     recording = false, memoMode = false, latched = false;
static uint32_t recStart = 0, pressAt = 0;
static int      level = 0;             // 顔のアニメーション用の音量 (0-32767)

static int16_t* playBuf = nullptr;
static size_t   playLen = 0, playPos = 0;
static size_t   heardPos = 0;          // いま鳴っているあたり（口の動き用の見積もり）
static uint32_t heardAt = 0;
static bool     playEnded = true, playing = false;
static uint32_t playRate = 24000;      // 読み上げ音声のサンプルレート（audio_start で届く）

// 端末内の音声合成 (chibi-tts)。合成は別タスクで行い、できた発話から playBuf に足していく
static constexpr size_t UTT_MAX = 24000 * 25;      // 1 発話は最長 25 秒
static volatile bool chibiReady = false, synthPending = false, synthBusy = false, synthCancel = false;
static String   synthText, chibiNote;
static int      chibiRate = 24000;
static int16_t* uttBuf = nullptr;
static uint8_t  ttsLocal = 1;          // 1 = 端末内で合成 / 0 = Mac で合成した音声を受け取る
static uint8_t  voiceIdx = 1;          // 0 = yamato / 1 = mio

static uint8_t  volume = 64;            // 0〜255。160 は大きすぎた
static uint32_t lastTouch = 0, lastDraw = 0;
static bool     dimmed = false, dirty = true;
static String   bridgeHost;
static uint16_t bridgePort = BRIDGE_PORT;

// ---------------------------------------------------------------- 小物
static bool hit(int x, int y, int rx, int ry, int rw, int rh) { return x >= rx && x < rx + rw && y >= ry && y < ry + rh; }

static uint32_t accent() {
  if (agents.empty()) return 0x8A8A8AU;
  return agents[agentIdx].key == "dots" ? 0x19C37DU : 0xE0805AU;   // dots=緑 / duet=橙
}

static void wake() {
  lastTouch = millis();
  if (dimmed) { M5.Display.setBrightness(160); dimmed = false; }
  dirty = true;
}

static void sendJson(JsonDocument& d) {
  if (!wsUp) return;
  String s;
  serializeJson(d, s);
  ws.sendTXT(s);
}

static void sendSimple(const char* t) { JsonDocument d; d["t"] = t; sendJson(d); }

// 日本語は空白で区切れないので 1 文字ずつ幅を足して折り返す
static std::vector<String> wrapText(const String& s, const lgfx::IFont* font, int maxW, size_t maxLines = 300) {
  std::vector<String> out;
  cv.setFont(font);
  String line; int w = 0;
  const char* p = s.c_str();
  while (*p && out.size() < maxLines) {
    if (*p == '\n') { out.push_back(line); line = ""; w = 0; ++p; continue; }
    uint8_t c = (uint8_t)*p;
    int n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
    char ch[5] = {0};
    for (int i = 0; i < n && p[i]; ++i) ch[i] = p[i];
    p += strlen(ch);
    int cw = cv.textWidth(ch);
    if (w + cw > maxW && line.length()) { out.push_back(line); line = ""; w = 0; }
    line += ch; w += cw;
  }
  if (line.length()) out.push_back(line);
  return out;
}

// ---------------------------------------------------------------- 音声の向き切り替え
// マイクとスピーカーは I2S を共有していて同時に使えないので、使う側だけを有効にする
static void setAudio(Audio a) {
  if (audio == a) return;
  if (audio == AU_MIC) { while (M5.Mic.isRecording()) M5.delay(1); M5.Mic.end(); }
  if (audio == AU_SPK) { M5.Speaker.stop(); M5.Speaker.end(); }
  if (a == AU_MIC) M5.Mic.begin();
  if (a == AU_SPK) { M5.Speaker.begin(); M5.Speaker.setVolume(volume); }
  audio = a;
}

static void stopPlayback() {
  synthCancel = true; synthPending = false;
  if (audio == AU_SPK) M5.Speaker.stop();
  playLen = playPos = 0; heardPos = 0; playEnded = true; playing = false;
}

static int peakOf(const int16_t* b, size_t n) {
  int pk = 0;
  for (size_t i = 0; i < n; i += 4) { int v = abs(b[i]); if (v > pk) pk = v; }
  return pk;
}

// ---------------------------------------------------------------- 録音
static void startListen(bool memo) {
  if (!helloOk || recording) return;
  stopPlayback();
  JsonDocument d; d["t"] = "ptt_start"; d["mode"] = memo ? "memo" : "ask"; sendJson(d);
  setAudio(AU_MIC);
  memoMode = memo; recording = true; micCount = 0; micIdx = 0; recStart = millis();
  heard = ""; note = "";
  state = ST_LISTEN; screen = SC_MAIN; dirty = true;
}

static void stopListen(bool cancel = false) {
  if (!recording) return;
  recording = false; latched = false;
  while (M5.Mic.isRecording()) M5.delay(1);
  if (!cancel) {
    // record() は 2 本先まで予約できるので、まだ送っていない最後の 1〜2 本を送る
    for (uint32_t k = (micCount < 2 ? micCount : 2); k > 0; --k)
      ws.sendBIN((uint8_t*)micBuf[(micIdx + 4 - k) & 3], MIC_N * 2);
  }
  setAudio(AU_SPK);
  if (cancel) { sendSimple("cancel"); state = ST_IDLE; }
  else        { sendSimple("ptt_end"); state = ST_TRANSCRIBE; }
  level = 0; dirty = true;
}

static void micPump() {
  if (!recording) return;
  if (M5.Mic.record(micBuf[micIdx], MIC_N, RATE)) {
    if (micCount >= 2) {                       // 2 本前のバッファは録り終わっている
      int16_t* done = micBuf[(micIdx + 2) & 3];
      level = peakOf(done, MIC_N);
      ws.sendBIN((uint8_t*)done, MIC_N * 2);
    }
    micIdx = (micIdx + 1) & 3; ++micCount;
  }
  if (!memoMode && millis() - recStart > ASK_LIMIT_MS) stopListen();
}

// ---------------------------------------------------------------- 再生
static void playPump() {
  if (!playing) return;
  if (audio != AU_SPK) setAudio(AU_SPK);
  size_t avail = playLen - playPos;
  // 届いているぶんをまとめて渡す。小分けにして loop() から継ぎ足すと、合成で loop() が遅いときに音が途切れる。
  // （playBuf は再生が終わるまで書き換えないので、ポインタのまま渡してよい）
  // 受信中は 0.3 秒ぶん貯まってから流す
  if (M5.Speaker.isPlaying(0) < 2 && avail > 0 && (playEnded || avail >= playRate * 3 / 10)) {
    M5.Speaker.playRaw(playBuf + playPos, avail, playRate, false, 1, 0, false);
    playPos += avail; avail = 0;
  }
  // 口の動き用の音量。再生中だけ進む時計で、いま鳴っているあたりを見る
  uint32_t now = millis();
  if (M5.Speaker.isPlaying(0)) {
    heardPos += (size_t)(now - heardAt) * playRate / 1000;
    if (heardPos > playPos) heardPos = playPos;
    size_t n = min((size_t)(playRate / 20), playPos - heardPos);
    level = n ? peakOf(playBuf + heardPos, n) : 0;
  } else {
    level = 0;
  }
  heardAt = now;
  if (playEnded && avail == 0 && !M5.Speaker.isPlaying(0)) {
    playing = false; level = 0;
    if (state == ST_SPEAK) state = ST_IDLE;
    dirty = true;
  }
}

// ---------------------------------------------------------------- 端末内の音声合成
static void sendTtsMode() {
  JsonDocument d; d["t"] = "tts"; d["mode"] = (ttsLocal && chibiReady) ? "device" : "bridge"; sendJson(d);
}

// models パーティション（tools/make_models.py で作ったファイル）からモデルを読み、文章が来るたびに合成する
static void chibiTask(void*) {
  const esp_partition_t* part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "models");
  const void* map = nullptr; esp_partition_mmap_handle_t handle;
  if (!part || esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &map, &handle) != ESP_OK || memcmp(map, "CHB1", 4)) {
    chibiNote = "音声モデルが書き込まれていません";
    vTaskDelete(nullptr);
  }
  const uint8_t* base = (const uint8_t*)map;
  const uint32_t* tab = (const uint32_t*)(base + 8);       // (位置, 長さ) × 3: tts, yomi, words
  uint8_t* gguf[2];
  for (int i = 0; i < 2; ++i) {                             // フラッシュより速いので PSRAM に写して使う
    gguf[i] = (uint8_t*)heap_caps_aligned_alloc(16, tab[i * 2 + 1], MALLOC_CAP_SPIRAM);
    if (!gguf[i]) { chibiNote = "メモリが足りません"; vTaskDelete(nullptr); }
    memcpy(gguf[i], base + tab[i * 2], tab[i * 2 + 1]);
  }
  // 行列計算は 2 コアに分ける。このタスクはコア 0 にいるので、相方のスレッドはコア 1 に置く
  // （コア 1 には画面と再生の loop() もいる。同じ優先度なので交代で動く）
  esp_pthread_cfg_t pc = esp_pthread_get_default_config();
  pc.stack_size = 24 * 1024; pc.prio = 1; pc.pin_to_core = 1; pc.inherit_cfg = false;
  esp_pthread_set_cfg(&pc);
  chibi_two_threads(true);
  int rate = chibi_init(gguf[0], tab[1], gguf[1], tab[3], base + tab[4], tab[5]);
  if (rate < 0) { chibiNote = String("chibi-tts: ") + chibi_error(); vTaskDelete(nullptr); }
  chibiRate = rate;
  chibiReady = true;
  // 丸めた重みの取り置きは、合成中の作業領域として 8 MB 残る量まで。使い切ると長い文の途中で確保に失敗して再起動する
  size_t spare = heap_caps_get_free_size(MALLOC_CAP_SPIRAM), keep = spare > (8u << 20) ? spare - (8u << 20) : 0;
  chibi_keep_bytes(keep);
  Serial.printf("chibi-tts ready, %d Hz, free psram %u KB, keep %u KB\n", rate, (unsigned)(spare / 1024), (unsigned)(keep / 1024));
  for (;;) {
    if (!synthPending) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
    String text = synthText;
    synthPending = false; synthCancel = false; synthBusy = true;
    chibi_begin((const uint8_t*)text.c_str(), text.length());
    for (;;) {
      uint32_t t0 = millis();
      int got = chibi_next(voiceIdx, 1.0f, uttBuf, UTT_MAX);
      if (got <= 0 || synthCancel) break;
      uint32_t hash = 2166136261u;   // 計測スケッチ (ChibiBench) の結果と照合するための値
      for (int i = 0; i < got; ++i) hash = (hash ^ (uint16_t)uttBuf[i]) * 16777619u;
      Serial.printf("synth %.2f s in %lu ms, hash %08lx, free psram %u KB (min %u)\n", got / (float)rate, millis() - t0, (unsigned long)hash,
                    (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024), (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM) / 1024));
      size_t n = min((size_t)got, PLAY_MAX - playLen);
      memcpy(playBuf + playLen, uttBuf, n * 2);
      playLen += n;
    }
    synthBusy = false;
    if (!synthCancel) playEnded = true;
  }
}

// ---------------------------------------------------------------- ブリッジからの受信
static void openView(const String& title, const String& text) {
  viewTitle = title;
  viewLines = wrapText(text, F_M, W - 32);
  viewScroll = 0; screen = SC_VIEW; dirty = true;
}

static void onJson(const char* payload, size_t len) {
  JsonDocument d;
  if (deserializeJson(d, payload, len)) return;
  const char* t = d["t"] | "";
  if (!strcmp(t, "hello") || !strcmp(t, "agents")) {
    String cur = agents.empty() ? String(d["agent"] | "") : agents[agentIdx].key;
    if (!strcmp(t, "hello")) { cur = String(d["agent"] | ""); helloOk = true; state = ST_IDLE; sendTtsMode(); }
    agents.clear();
    for (JsonObject a : d["agents"].as<JsonArray>())
      agents.push_back({String(a["key"] | ""), String(a["label"] | ""), a["ready"] | false});
    agentIdx = 0;
    for (size_t i = 0; i < agents.size(); ++i) if (agents[i].key == cur) agentIdx = i;
    if (d["presets"].is<JsonArray>()) {
      presets.clear();
      for (JsonVariant p : d["presets"].as<JsonArray>()) if (presets.size() < 6) presets.push_back(String(p.as<const char*>()));
    }
  } else if (!strcmp(t, "state")) {
    const char* s = d["s"] | "";
    note = String(d["note"] | "");
    if (recording) return;                       // 録音中は手元の表示を優先
    if      (!strcmp(s, "idle"))         { if (!playing) state = ST_IDLE; }
    else if (!strcmp(s, "transcribing")) state = ST_TRANSCRIBE;
    else if (!strcmp(s, "thinking"))     state = ST_THINK;
    else if (!strcmp(s, "speaking"))     state = ST_SPEAK;
    else if (!strcmp(s, "error"))        { state = ST_ERROR; if (audio == AU_SPK) M5.Speaker.tone(330, 180); }
  } else if (!strcmp(t, "heard")) {
    heard = String(d["text"] | "");
  } else if (!strcmp(t, "reply")) {
    reply = String(d["text"] | "");
    replyPartial = d["partial"] | false;
    hasNotif = false;
    if (screen == SC_VIEW) { int keep = viewScroll; openView("返事", reply); viewScroll = keep; }
  } else if (!strcmp(t, "mictest")) {
    // 動作確認用: 1 秒だけ録音状態にしてからスピーカーに戻す（録音直後の再生を、画面に触れずに再現する）
    if (!recording) {
      stopPlayback();
      setAudio(AU_MIC);
      uint32_t until = millis() + 1000;
      while (millis() < until) { M5.Mic.record(micBuf[0], MIC_N, RATE); M5.delay(5); }
      while (M5.Mic.isRecording()) M5.delay(1);
      setAudio(AU_SPK);
    }
  } else if (!strcmp(t, "shot")) {
    // 説明書き用: 指定の場面を描き、画面の中身 (RGB565) をシリアルに出す。状態は元に戻す
    String sc = String(d["scene"] | "idle");
    State s0 = state; Screen c0 = screen; String h0 = heard, r0 = reply, n0 = notifText;
    bool rec0 = recording, memo0 = memoMode, lat0 = latched, nt0 = hasNotif, rp0 = replyPartial; uint32_t rs0 = recStart;
    screen = SC_MAIN; hasNotif = false; recording = false; memoMode = false; latched = false; replyPartial = false; heard = ""; reply = "";
    if (sc == "listen")      { state = ST_LISTEN; recording = true; recStart = millis() - 12000; }
    else if (sc == "memo")   { state = ST_LISTEN; recording = true; memoMode = true; recStart = millis() - 754000; }
    else if (sc == "think")  { state = ST_THINK; heard = "明日の予定を教えて"; }
    else if (sc == "speak")  { state = ST_SPEAK; reply = "明日は10時から打ち合わせが1件あります。午後は空いています。"; }
    else if (sc == "notify") { state = ST_IDLE; hasNotif = true; notifText = "頼まれていた下調べが終わりました。"; }
    else if (sc == "preset") { state = ST_IDLE; screen = SC_PRESET; }
    else                     { state = ST_IDLE; }
    draw();
    const uint8_t* px = (const uint8_t*)cv.getBuffer();
    size_t total = (size_t)W * H * 2;
    Serial.printf("\nSHOT %u\n", (unsigned)total);
    for (size_t o = 0; o < total; o += 1024) { Serial.write(px + o, min((size_t)1024, total - o)); Serial.flush(); }
    Serial.print("\nSHOTEND\n");
    state = s0; screen = c0; heard = h0; reply = r0; notifText = n0; recording = rec0; memoMode = memo0; latched = lat0;
    hasNotif = nt0; replyPartial = rp0; recStart = rs0; dirty = true;
  } else if (!strcmp(t, "notify")) {
    notifText = String(d["text"] | "");
    hasNotif = true;
    wake();
    if (!recording && !playing) { setAudio(AU_SPK); M5.Speaker.tone(1047, 90); M5.delay(110); M5.Speaker.tone(1319, 140); }
  } else if (!strcmp(t, "audio_start")) {
    playRate = constrain((int)(d["rate"] | 24000), 8000, 48000);
    playLen = playPos = 0; heardPos = 0; playEnded = false; playing = true; state = ST_SPEAK;
  } else if (!strcmp(t, "say")) {
    // 端末内で合成して話す。準備できていなければ Mac に合成を頼み直す
    String text = String(d["text"] | "");
    if (ttsLocal && chibiReady) {
      stopPlayback();
      playRate = chibiRate; playLen = playPos = 0; heardPos = 0; playEnded = false; playing = true; state = ST_SPEAK;
      synthText = text; synthPending = true;
    } else {
      sendTtsMode();
      JsonDocument q; q["t"] = "speak"; q["text"] = text; sendJson(q);
    }
  } else if (!strcmp(t, "audio_end")) {
    playEnded = true;
  } else if (!strcmp(t, "error")) {
    state = ST_ERROR; note = "トークンが違います";
  }
  dirty = true;
}

static void wsEvent(WStype_t type, uint8_t* payload, size_t len) {
  switch (type) {
    case WStype_CONNECTED: {
      wsUp = true;
      JsonDocument d; d["t"] = "hello"; d["token"] = BRIDGE_TOKEN; sendJson(d);
      break;
    }
    case WStype_DISCONNECTED:
      wsUp = helloOk = false; recording = false; stopPlayback();
      state = ST_OFFLINE; note = "ブリッジに接続中…"; dirty = true;
      break;
    case WStype_TEXT:
      onJson((const char*)payload, len);
      break;
    case WStype_BIN:
      if (playing && !playEnded && playBuf) {
        size_t n = len / 2;
        if (playLen + n > PLAY_MAX) n = PLAY_MAX - playLen;
        memcpy(playBuf + playLen, payload, n * 2);
        playLen += n;
      }
      break;
    default: break;
  }
}

// ---------------------------------------------------------------- 描画
static void drawFace(int cx, int cy) {
  uint32_t now = millis(), col = 0xF4F0E8U, ac = accent();
  int ex = 78, ew = 56, eh = 84, dy = 0, dx = 0;
  float lv = min(1.0f, level / 12000.0f);
  switch (state) {
    case ST_OFFLINE: col = 0x555555U; eh = 10; break;
    case ST_IDLE: {
      uint32_t ph = now % 4200;
      if (ph < 140) eh = 10;                                   // まばたき
      break;
    }
    case ST_LISTEN:
      ew = eh = 78;
      cv.drawCircle(cx, cy, 150 + (int)(lv * 26), ac);
      cv.drawCircle(cx, cy, 151 + (int)(lv * 26), ac);
      break;
    case ST_TRANSCRIBE: eh = 14; break;
    case ST_THINK: dy = -16; dx = (int)(sinf(now / 500.0f) * 14); break;
    case ST_SPEAK: eh = 70; break;
    case ST_ERROR: break;
  }
  if (state == ST_ERROR) {
    for (int s = -1; s <= 1; s += 2) {
      int x = cx + s * ex;
      cv.drawWideLine(x - 26, cy - 26, x + 26, cy + 26, 5, 0xE5484DU);
      cv.drawWideLine(x - 26, cy + 26, x + 26, cy - 26, 5, 0xE5484DU);
    }
  } else {
    for (int s = -1; s <= 1; s += 2)
      cv.fillRoundRect(cx + s * ex - ew / 2 + dx, cy - eh / 2 + dy, ew, eh, min(ew, eh) / 2, col);
  }
  // 口
  int my = cy + 92;
  if (state == ST_SPEAK)       cv.fillEllipse(cx, my, 30, 6 + (int)(lv * 26), col);
  else if (state == ST_LISTEN) cv.fillCircle(cx, my, 9, col);
  else if (state == ST_THINK || state == ST_TRANSCRIBE) {
    int k = (now / 300) % 4;
    for (int i = 0; i < 3; ++i) cv.fillCircle(cx - 26 + i * 26, my, i < k ? 7 : 4, i < k ? ac : 0x666666U);
  } else if (state == ST_IDLE) cv.fillArc(cx, my - 10, 26, 21, 20, 160, col);
  else                         cv.fillRoundRect(cx - 22, my - 3, 44, 6, 3, col);
  if (hasNotif) {                                               // 新着バッジ
    cv.fillCircle(cx + 150, cy - 86, 24, ac);
    cv.setFont(F_L); cv.setTextColor(0x101010U); cv.setTextDatum(middle_center);
    cv.drawString("!", cx + 150, cy - 86);
  }
}

static void button(int x, int y, int w, int h, const char* label, uint32_t bg, uint32_t fg, const lgfx::IFont* f = F_M) {
  cv.fillRoundRect(x, y, w, h, 18, bg);
  cv.setFont(f); cv.setTextColor(fg); cv.setTextDatum(middle_center);
  cv.drawString(label, x + w / 2, y + h / 2);
}

static void drawTop() {
  uint32_t ac = accent();
  cv.fillCircle(26, 28, 9, (helloOk && !agents.empty() && agents[agentIdx].ready) ? ac : 0x555555U);
  cv.setFont(F_M); cv.setTextColor(0xFFFFFFU); cv.setTextDatum(middle_left);
  cv.drawString(agents.empty() ? "P4X Charm" : agents[agentIdx].label.c_str(), 46, 28);
  for (size_t i = 0; i < agents.size(); ++i)                   // どれを選んでいるかの点
    cv.fillCircle(W / 2 - 8 * (int)(agents.size() - 1) + 16 * (int)i + 96, 28, 4, (int)i == agentIdx ? 0xFFFFFFU : 0x555555U);
  int bat = M5.Power.getBatteryLevel();
  cv.setFont(F_S); cv.setTextDatum(middle_right); cv.setTextColor(0x9A9A9AU);
  String r = wsUp ? "" : (WiFi.status() == WL_CONNECTED ? "未接続 " : "Wi-Fi× ");
  if (bat >= 0 && bat <= 100) r += String(bat) + "%";
  cv.drawString(r.c_str(), W - 14, 28);
}

static void drawMain() {
  drawTop();
  drawFace(W / 2, 168);
  // 状態と文面
  String head, body;
  switch (state) {
    case ST_OFFLINE:    head = note.length() ? note : String("接続中…"); break;
    case ST_LISTEN: {
      uint32_t s = (millis() - recStart) / 1000;
      const uint32_t lim = ASK_LIMIT_MS / 1000;      // 「話す」は ASK_LIMIT_MS で自動的に送信する
      char b[48];
      if (memoMode)           snprintf(b, sizeof(b), "メモ録音中 %lu:%02lu", s / 60, s % 60);
      else if (s + 10 >= lim) snprintf(b, sizeof(b), "あと%lu秒で送信します", s < lim ? lim - s : 0);
      else                    snprintf(b, sizeof(b), "聞いています %lu秒／%lu秒", s, lim);
      head = b;
      if (memoMode) body = "もう一度押すと終了";
      else body = String(lim) + "秒以内で話してください。" + (latched ? "もう一度押すと送信" : "指を離すと送信");
      break;
    }
    case ST_TRANSCRIBE: head = "文字にしています"; break;
    case ST_THINK:      head = "考えています"; body = replyPartial ? reply : heard; break;
    case ST_SPEAK:      head = (synthBusy && playPos >= playLen) ? "声を作っています…" : ""; body = reply; break;
    case ST_ERROR:      head = note.length() ? note : String("うまくいきませんでした"); break;
    case ST_IDLE:
      if (hasNotif) { head = "新しいお知らせ（タップで開く）"; body = notifText; }
      else if (!agents.empty() && !agents[agentIdx].ready) head = "Mac でログインが必要です";
      else if (reply.length()) body = reply;
      else body = String("「話す」は1回") + (ASK_LIMIT_MS / 1000) + "秒以内で話してください";
      break;
  }
  int y = 292;
  if (head.length()) {
    cv.setFont(F_S); cv.setTextDatum(top_center); cv.setTextColor(state == ST_ERROR ? 0xE5484DU : accent());
    cv.drawString(head.c_str(), W / 2, y); y += 28;
  }
  if (body.length()) {
    auto lines = wrapText(body, F_S, W - 40, head.length() ? 2 : 3);
    cv.setFont(F_S); cv.setTextDatum(top_left); cv.setTextColor(0xD8D8D8U);
    for (auto& l : lines) { cv.drawString(l.c_str(), 20, y); y += 26; }
  }
  // 下のボタン
  bool busy = state == ST_TRANSCRIBE || state == ST_THINK || state == ST_SPEAK;
  bool memoRec = recording && memoMode, askRec = recording && !memoMode;
  button(16, 394, 116, 72, memoRec ? "終了" : "メモ", memoRec ? 0xE5484DU : 0x2A2A2AU, 0xFFFFFFU);
  button(148, 386, 184, 84, askRec ? "送信" : busy ? "止める" : "話す",
         askRec ? 0xE5484DU : busy ? 0x444444U : accent(), askRec || busy ? 0xFFFFFFU : 0x101010U, F_L);
  button(348, 394, 116, 72, "返信", 0x2A2A2AU, 0xFFFFFFU);
}

static void drawView() {
  cv.setFont(F_M); cv.setTextDatum(top_left); cv.setTextColor(0xEAEAEAU);
  int lh = 32, top = 60, y = top - viewScroll;
  cv.setClipRect(0, top, W, H - top - 88);
  for (auto& l : viewLines) { if (y > top - lh && y < H - 88) cv.drawString(l.c_str(), 16, y); y += lh; }
  cv.clearClipRect();
  cv.setFont(F_S); cv.setTextColor(accent()); cv.setTextDatum(middle_left);
  cv.drawString(viewTitle.c_str(), 16, 30);
  button(16, 400, 140, 64, "読む", 0x2A2A2AU, 0xFFFFFFU);
  button(170, 400, 140, 64, "返信", 0x2A2A2AU, 0xFFFFFFU);
  button(324, 400, 140, 64, "閉じる", accent(), 0x101010U);
}

static void drawPreset() {
  cv.setFont(F_S); cv.setTextColor(accent()); cv.setTextDatum(middle_left);
  cv.drawString("返信をえらぶ", 16, 30);
  for (size_t i = 0; i < presets.size() && i < 5; ++i)
    button(16, 56 + (int)i * 66, W - 32, 58, presets[i].c_str(), 0x242424U, 0xFFFFFFU, F_S);
  button(16, 400, 96, 64, "音-", 0x2A2A2AU, 0xFFFFFFU, F_S);
  button(124, 400, 96, 64, "音+", 0x2A2A2AU, 0xFFFFFFU, F_S);
  // 読み上げ音声をどこで作るか（本体 = 端末内の chibi-tts、Mac = ブリッジ）
  button(232, 400, 80, 64, (ttsLocal && chibiReady) ? "本体" : "Mac", 0x2A2A2AU, chibiReady ? accent() : 0x777777U, F_S);
  button(324, 400, 140, 64, "閉じる", accent(), 0x101010U);
}

static void draw() {
  cv.fillSprite(0x101010U);
  if (screen == SC_VIEW) drawView(); else if (screen == SC_PRESET) drawPreset(); else drawMain();
  cv.pushSprite(0, 0);
}

// ---------------------------------------------------------------- タッチ
static void switchAgent(int dir) {
  if (agents.size() < 2 || recording) return;
  agentIdx = (agentIdx + dir + agents.size()) % agents.size();
  JsonDocument d; d["t"] = "switch"; d["agent"] = agents[agentIdx].key; sendJson(d);
  reply = heard = ""; hasNotif = false;
  if (audio == AU_SPK && !playing) M5.Speaker.tone(660, 60);
}

static void sendText(const String& text) {
  if (!helloOk) return;
  stopPlayback();
  JsonDocument d; d["t"] = "text"; d["text"] = text; sendJson(d);
  heard = text; reply = ""; hasNotif = false; state = ST_THINK; screen = SC_MAIN;
}

static void touchMain(const m5::touch_detail_t& t) {
  bool onTalk = hit(t.base_x, t.base_y, 148, 380, 184, 100);
  if (t.wasPressed() && onTalk) {
    pressAt = millis();
    if (recording && !memoMode)      stopListen();              // 押しっぱなしにしない録音を終える
    else if (recording)              {}
    else if (state == ST_TRANSCRIBE || state == ST_THINK || state == ST_SPEAK) {
      stopPlayback(); sendSimple("cancel"); state = ST_IDLE;
    } else                           { startListen(false); latched = false; pressAt = millis(); }
    return;
  }
  if (t.wasReleased() && onTalk && recording && !memoMode && !latched) {
    if (millis() - pressAt < 350) latched = true;               // 短いタップ → 次に押すまで録音を続ける
    else stopListen();
    return;
  }
  if (t.wasFlicked() && t.base_y > 52 && t.base_y < 290 && abs(t.distanceX()) > 60) {
    switchAgent(t.distanceX() < 0 ? 1 : -1);
    return;
  }
  if (!t.wasClicked()) return;
  if (hit(t.x, t.y, 0, 0, W, 52)) switchAgent(1);
  else if (hit(t.x, t.y, 16, 386, 116, 90)) {
    if (recording && memoMode) stopListen(); else if (!recording) startListen(true);
  } else if (hit(t.x, t.y, 348, 386, 116, 90)) screen = SC_PRESET;
  else if (t.y > 52 && t.y < 380 && !recording) {
    if (hasNotif) { hasNotif = false; openView("お知らせ", notifText); }
    else if (reply.length()) openView("返事", reply);
  }
}

static void touchView(const m5::touch_detail_t& t) {
  int maxScroll = max(0, (int)viewLines.size() * 32 - (H - 60 - 88) + 16);
  if (t.isDragging() || t.isFlicking()) {
    viewScroll = constrain(viewScroll - t.deltaY(), 0, maxScroll);
    return;
  }
  if (!t.wasClicked() || t.y < 392) return;
  if (t.x < 163) {
    stopPlayback();
    String all; for (auto& l : viewLines) { all += l; if (all.length() > 1500) break; }
    JsonDocument d; d["t"] = "speak"; d["text"] = all; sendJson(d);
  } else if (t.x < 317) screen = SC_PRESET;
  else screen = SC_MAIN;
}

static void touchPreset(const m5::touch_detail_t& t) {
  if (!t.wasClicked()) return;
  if (t.y >= 392) {
    if (t.x < 118 || t.x < 226) {
      int step = volume <= 64 ? 8 : volume <= 128 ? 16 : 32;      // 小さい音量ほど細かく
      int v = t.x < 118 ? volume - (volume <= 64 ? 8 : volume <= 144 ? 16 : 32) : volume + step;
      volume = constrain(v, 8, 255);
      prefs.putUChar("vol2", volume);
      if (audio == AU_SPK) { M5.Speaker.setVolume(volume); if (!playing) M5.Speaker.tone(880, 80); }
    } else if (t.x < 317) {
      if (chibiReady) { ttsLocal = !ttsLocal; prefs.putUChar("ttsLocal", ttsLocal); sendTtsMode(); }
    } else screen = SC_MAIN;
    return;
  }
  int i = (t.y - 56) / 66;
  if (t.y >= 56 && i >= 0 && i < (int)presets.size() && i < 5) sendText(presets[i]);
}

static void handleTouch() {
  auto t = M5.Touch.getDetail();
  if (t.state == m5::touch_state_t::none) return;
  bool wasDim = dimmed;
  wake();
  if (wasDim) return;                                           // 暗い画面を起こすだけのタッチ
  if (screen == SC_VIEW) touchView(t); else if (screen == SC_PRESET) touchPreset(t); else touchMain(t);
  dirty = true;
}

// ---------------------------------------------------------------- 接続
static void splash(const char* msg) {
  cv.fillSprite(0x101010U);
  cv.setFont(F_L); cv.setTextColor(0xFFFFFFU); cv.setTextDatum(middle_center);
  cv.drawString("P4X Charm", W / 2, 200);
  cv.setFont(F_S); cv.setTextColor(0x9A9A9AU);
  cv.drawString(msg, W / 2, 260);
  cv.pushSprite(0, 0);
}

static bool findBridge() {
  bridgeHost = BRIDGE_HOST;
  if (bridgeHost.length()) return true;
  // BRIDGE_HOST が空なら、ブリッジが Bonjour で出している _p4xcharm._tcp を探す
  int n = MDNS.queryService("p4xcharm", "tcp");
  if (n <= 0) return false;
  bridgeHost = MDNS.address(0).toString();
  bridgePort = MDNS.port(0);
  return true;
}

void setup() {
  auto cfg = M5.config();
  cfg.serial_baudrate = 115200;
  M5.begin(cfg);
  M5.Display.setBrightness(160);
  cv.setPsram(true);
  cv.setColorDepth(16);
  cv.createSprite(W, H);
  prefs.begin("p4xcharm");
  volume = prefs.getUChar("vol2", 64);    // 既定を下げたので、保存先の名前を変えて古い値を引き継がない
  ttsLocal = prefs.getUChar("ttsLocal", 1);
  // 既定では小さな確保が内蔵 RAM（数百 KB）に置かれ、chibi-tts の辞書の読み込みで使い切る。すべて PSRAM に回す
  heap_caps_malloc_extmem_enable(0);
  uttBuf = (int16_t*)heap_caps_malloc(UTT_MAX * sizeof(int16_t), MALLOC_CAP_SPIRAM);
  // 合成は数十秒 CPU を使い続けるので、コア 0 を合成に明け渡す。アイドルタスクが回らなくなるため、
  // コア 0 のアイドル監視 (task_wdt) は止めておく。画面・通信・再生はコア 1 の loop で動く
  esp_task_wdt_config_t wdt = {.timeout_ms = 10000, .idle_core_mask = 0, .trigger_panic = false};
  esp_task_wdt_reconfigure(&wdt);
  xTaskCreatePinnedToCore(chibiTask, "chibi", 32 * 1024, nullptr, 1, nullptr, 0);
  playBuf = (int16_t*)heap_caps_malloc(PLAY_MAX * sizeof(int16_t), MALLOC_CAP_SPIRAM);
  setAudio(AU_SPK);

  splash("Wi-Fi につないでいます");
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  for (uint32_t t0 = millis(); WiFi.status() != WL_CONNECTED;) {
    M5.delay(200);
    if (millis() - t0 > 30000) { splash("Wi-Fi につながりません（secrets.h を確認）"); t0 = millis(); WiFi.reconnect(); }
  }
  MDNS.begin("p4xcharm");
  splash("ブリッジを探しています");
  while (!findBridge()) { splash("Mac で charm serve を起動してください"); M5.delay(2000); }
  Serial.printf("bridge %s:%u\n", bridgeHost.c_str(), bridgePort);

  ws.begin(bridgeHost.c_str(), bridgePort, "/ws");
  ws.onEvent(wsEvent);
  ws.setReconnectInterval(3000);
  ws.enableHeartbeat(15000, 4000, 2);
  note = "ブリッジに接続中…";
  lastTouch = millis();
}

void loop() {
  M5.update();
  ws.loop();
  handleTouch();
  micPump();
  playPump();

  uint32_t now = millis();
  bool anim = state != ST_IDLE || screen != SC_MAIN || now % 4200 < 200;
  if (!dimmed && !recording && !playing && !hasNotif && state == ST_IDLE && now - lastTouch > DIM_AFTER_MS) {
    M5.Display.setBrightness(24); dimmed = true;
  }
  if (state != ST_IDLE && state != ST_OFFLINE && dimmed) wake();
  // 録音中はマイクを優先して描画を減らす。声を作っている間は、コア 1 を合成に譲るためもっと減らす
  // （毎秒 25 回描くと合成が 1.5 倍遅くなった。実機計測 2026-12-26）
  uint32_t interval = synthBusy ? 250 : recording ? 100 : 40;
  if ((dirty || anim) && now - lastDraw >= interval) {
    draw();
    lastDraw = now; dirty = false;
  }
  if (!recording) M5.delay(2);
}
