// chibi-tts が CoreP4X の中でどれだけの速さで動くかを測る。結果はシリアル (115200) と画面に出る。
#include <M5Unified.h>
#include <esp_partition.h>
#include <esp_heap_caps.h>
#include <esp_pthread.h>
#include <esp_task_wdt.h>
#include <chibi_p4x.h>

static const char* TEXT = "聞こえています。今日は予約台帳の修正が2件、レビュー待ちです。";
static int16_t* pcm;
static volatile bool done = false;

static void say(const char* fmt, ...) {
  char b[160]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
  Serial.println(b); M5.Display.println(b);
}

static void bench(void*) {
  const esp_partition_t* part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "models");
  if (!part) { say("no models partition"); done = true; vTaskDelete(nullptr); }
  const void* map; esp_partition_mmap_handle_t h;
  if (esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &map, &h) != ESP_OK) { say("mmap failed"); done = true; vTaskDelete(nullptr); }
  const uint8_t* base = (const uint8_t*)map;
  if (memcmp(base, "CHB1", 4)) { say("models not flashed"); done = true; vTaskDelete(nullptr); }
  const uint32_t* tab = (const uint32_t*)(base + 8);
  uint8_t* buf[2];
  uint32_t t0 = millis();
  for (int i = 0; i < 2; ++i) {             // GGUF は PSRAM に写して使う
    buf[i] = (uint8_t*)heap_caps_aligned_alloc(16, tab[i * 2 + 1], MALLOC_CAP_SPIRAM);
    memcpy(buf[i], base + tab[i * 2], tab[i * 2 + 1]);
  }
  say("copy %lu ms, free psram %u KB", millis() - t0, (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
  // 既定では小さな確保が内蔵 RAM（数百 KB）に置かれ、辞書の読み込みで使い切ってしまう。すべて PSRAM に回す
  heap_caps_malloc_extmem_enable(0);
  t0 = millis();
  int rate = chibi_init(buf[0], tab[1], buf[1], tab[3], base + tab[4], tab[5]);
  if (rate < 0) { say("init: %s", chibi_error()); done = true; vTaskDelete(nullptr); }
  say("init %lu ms, %d Hz, free psram %u KB", millis() - t0, rate, (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
  // 2 本目のスレッドはコア 0 に置く（このタスクはコア 1）
  esp_pthread_cfg_t pc = esp_pthread_get_default_config();
  pc.stack_size = 24 * 1024; pc.prio = 5; pc.pin_to_core = 0; pc.inherit_cfg = false;
  esp_pthread_set_cfg(&pc);
  for (int two = 2; two < 3; ++two) {   // 1: 16 ビット内積を PIE なしで（照合用） 2: PIE あり
  chibi_two_threads(true);
  chibi_fast(true);
  chibi_use_pie(two == 2);
  say("fast, pie: %d", two == 2);
  for (int voice = 1; voice < 2; ++voice) {
    int n = chibi_begin((const uint8_t*)TEXT, strlen(TEXT));
    say("voice %d: %d sentences", voice, n);
    for (;;) {
      t0 = millis();
      int got = chibi_next(voice, 1.0f, pcm, 24000 * 20);
      uint32_t ms = millis() - t0;
      if (got <= 0) { if (got < 0) say("error: %s", chibi_error()); break; }
      say(" %.2f s speech in %lu ms (x%.2f)", got / (float)rate, ms, got / (float)rate * 1000.0f / ms);
      Serial.printf("   %s\n", chibi_profile());
      uint32_t hash = 2166136261u;
      for (int i = 0; i < got; ++i) { hash = (hash ^ (uint16_t)pcm[i]) * 16777619u; }
      say(" hash %08lx", (unsigned long)hash);
      if (false) {   // 照合用に、短い文の音をそのまま 16 進で出す
        Serial.printf("PCMBEGIN %d\n", got);
        for (int i = 0; i < got; ++i) { Serial.printf("%04x", (uint16_t)pcm[i]); if (i % 64 == 63) { Serial.println(); Serial.flush(); } }
        Serial.println("\nPCMEND");
      }
      if (false) { M5.Speaker.playRaw(pcm, got, rate, false, 1, 0, true); while (M5.Speaker.isPlaying()) vTaskDelay(10); }
    }
  }
  }
  say("free psram %u KB, stack left %u", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024), (unsigned)uxTaskGetStackHighWaterMark(nullptr));
  say("BENCH DONE");
  done = true;
  vTaskDelete(nullptr);
}

void setup() {
  auto cfg = M5.config();
  cfg.serial_baudrate = 115200;
  M5.begin(cfg);
  M5.Display.setFont(&fonts::lgfxJapanGothic_20);
  M5.Speaker.begin(); M5.Speaker.setVolume(40);
  pcm = (int16_t*)heap_caps_malloc(24000 * 20 * 2, MALLOC_CAP_SPIRAM);
  delay(3000);                               // シリアルモニタをつなぐ時間
  say("ChibiBench start");
  esp_task_wdt_config_t wdt = {.timeout_ms = 10000, .idle_core_mask = 0, .trigger_panic = false};
  esp_task_wdt_reconfigure(&wdt);
  xTaskCreatePinnedToCore(bench, "chibi", 128 * 1024, nullptr, 5, nullptr, 1);
}

void loop() { delay(1000); if (done) Serial.println("(done)"); }
