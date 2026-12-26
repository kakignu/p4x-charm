// 内積 (PIE) の速度を、データの置き場所と大きさ別に測る
#include <M5Unified.h>
#include <esp_heap_caps.h>
extern "C" void p4_dots_s8(const int8_t* x, const int8_t* w, int32_t* out, int count);
#include <chibi_p4x.h>

static void run(const char* name, uint32_t caps, size_t xbytes) {
  int8_t* x = (int8_t*)heap_caps_aligned_alloc(16, xbytes, caps);
  int8_t* w = (int8_t*)heap_caps_aligned_alloc(16, 8 * 192, caps);
  int32_t* out = (int32_t*)heap_caps_malloc(6 * 4, caps);
  if (!x || !w || !out) { Serial.printf("%s %u KB: alloc failed\n", name, (unsigned)(xbytes / 1024)); return; }
  memset(x, 3, xbytes); memset(w, 5, 8 * 192);
  size_t rows = xbytes / 192; uint32_t sum = 0;
  uint32_t t0 = micros(); uint32_t blocks = 0;
  for (int pass = 0; pass < 24; ++pass)              // 出力 8 本ぶんの重みで全行をなめる、を 24 回
    for (size_t r = 0; r < rows; ++r)
      for (int k = 0; k < 8; ++k) { p4_dots_s8(x + r * 192, w + k * 192, out, 6); sum += out[0]; blocks += 6; }
  uint32_t us = micros() - t0;
  Serial.printf("%s x=%u KB: %.1f ns/block (%u blocks, sum %lu)\n", name, (unsigned)(xbytes / 1024), us * 1000.0f / blocks, (unsigned)blocks, (unsigned long)sum);
  heap_caps_free(x); heap_caps_free(w); heap_caps_free(out);
}

void setup() {
  auto cfg = M5.config(); M5.begin(cfg); Serial.begin(115200); delay(1500);
  Serial.printf("internal free %u KB (largest %u KB), psram free %u KB, cpu %lu MHz\n",
    (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024), (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
    (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024), (unsigned long)getCpuFrequencyMhz());
  for (size_t kb : {8, 32, 80, 160}) run("internal", MALLOC_CAP_INTERNAL, kb * 1024);
  for (size_t kb : {8, 32, 80, 160, 320}) run("psram", MALLOC_CAP_SPIRAM, kb * 1024);
  Serial.println("BENCH DONE");
}
void loop() { delay(1000); }
