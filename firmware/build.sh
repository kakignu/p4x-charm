#!/bin/zsh
# P4X Charm のファームウェアをビルドして書き込む。
#   firmware/build.sh compile            ビルドだけ
#   firmware/build.sh upload [port]      ビルドして書き込む
#   firmware/build.sh models [port]      音声モデル (chibi-tts / chibi-yomi) を models パーティションに書く（初回と更新時だけ）
#   firmware/build.sh rust               端末内の chibi-tts ライブラリ (firmware/chibi-p4x) をビルドし直す
set -e
DIR="${0:A:h}"
FQBN="m5stack:esp32:m5stack_corep4x:FlashSize=16M,PartitionScheme=custom"
PORT="${2:-$(ls /dev/cu.usbmodem* 2>/dev/null | head -1)}"
MODELS="$HOME/.p4x-charm/models"

compile() {
  arduino-cli compile --fqbn "$FQBN" --build-property upload.maximum_size=4194304 --library "$DIR/ChibiP4X" "$DIR/P4XCharm"
}

case "${1:-compile}" in
  compile) compile ;;
  upload)  compile && arduino-cli upload -p "$PORT" --fqbn "$FQBN" "$DIR/P4XCharm" ;;
  models)
    # GGUF は Hugging Face の simulacra-inc/chibi-tts と chibi-yomi の chibi-runtime/ にある
    OUT="$(mktemp -t p4x-models).bin"
    python3 "$DIR/tools/make_models.py" "$MODELS/gguf/chibi-runtime/chibi-tts-int4.gguf" \
      "$MODELS/gguf/chibi-runtime/chibi-yomi-int4.gguf" "$MODELS/words.tsv" "$OUT"
    ESPTOOL="$(ls -d "$HOME"/Library/Arduino15/packages/m5stack/tools/esptool_py/*/ | tail -1)esptool"
    "$ESPTOOL" --chip esp32p4 -p "$PORT" -b 921600 write_flash 0x410000 "$OUT"   # partitions.csv の models の位置
    rm -f "$OUT" ;;
  rust)
    # 2026-12 時点の最新 nightly は espidf 向けの std がビルドできないため、通る版に固定している
    export PATH="/opt/homebrew/opt/rustup/bin:$PATH"
    cd "$DIR/chibi-p4x"
    # --remap-path-prefix: できたライブラリに自分のホームフォルダの場所が残らないようにする
    RUSTFLAGS="--cfg espidf_time64 --remap-path-prefix=$HOME=/home/builder" cargo +nightly-2026-10-15 build --release --lib \
      -Zbuild-std=std,panic_abort --target riscv32imafc-esp-espidf
    cp target/riscv32imafc-esp-espidf/release/libchibi_p4x.a "$DIR/ChibiP4X/src/esp32p4/"
    # P4 の SIMD 命令 (PIE) は Rust のアセンブラが知らないので、Arduino のツールチェーンで組んでライブラリに足す
    GCCBIN="$(ls -d "$HOME"/Library/Arduino15/packages/m5stack/tools/esp-rv32/*/bin | tail -1)"
    "$GCCBIN/riscv32-esp-elf-gcc" -mabi=ilp32f -march=rv32imafc_zicsr_zifencei -c asm/p4_dots.S -o target/p4_dots.o
    "$GCCBIN/riscv32-esp-elf-ar" r "$DIR/ChibiP4X/src/esp32p4/libchibi_p4x.a" target/p4_dots.o ;;
  *) echo "usage: build.sh compile|upload|models|rust [port]"; exit 2 ;;
esac
