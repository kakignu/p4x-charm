// chibi-tts を端末内で動かすライブラリ (firmware/chibi-p4x を ESP32-P4 向けにビルドしたもの) の入口
#pragma once
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
// GGUF 2 つと words.tsv を渡して準備する。GGUF は 4 バイト境界にあり解放しないこと。戻り値はサンプルレート、失敗は -1
int32_t chibi_init(const uint8_t* tts, size_t tts_len, const uint8_t* yomi, size_t yomi_len, const uint8_t* words, size_t words_len);
// 読み上げる文章 (UTF-8)。戻り値は文の数、失敗は -1
int32_t chibi_begin(const uint8_t* text, size_t len);
// 次の 1 発話を合成して out に書く。戻り値はサンプル数、もう無ければ 0、失敗は -1
int32_t chibi_next(uint32_t voice, float speed, int16_t* out, size_t cap);
const char* chibi_error(void);
// 行列計算を 2 コアに分ける（音は変わらない）。スレッドの置き場所は esp_pthread_set_cfg で決める
void chibi_two_threads(bool on);
// 整数の内積に P4 の SIMD 命令 (PIE) を使う（既定は使う。音は変わらない。照合用）
void chibi_use_pie(bool on);
// 行列積を 16 ビット整数の内積で取る（既定は使う。速いが、音は元の計算とビット単位では一致しない）
void chibi_fast(bool on);
// 丸めた重みを取っておく量の上限（バイト）。多いほど速いが、合成中の作業領域が減る
void chibi_keep_bytes(size_t bytes);
// 直前までの段階ごとの所要時間 "名前=ms ..."（計測用）。読むと記録は消える
const char* chibi_profile(void);
#ifdef __cplusplus
}
#endif
