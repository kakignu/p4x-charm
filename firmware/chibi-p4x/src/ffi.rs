//! ファームウェア (C++) から呼ぶ入口。1 つの話者を持ち、文章を 1 発話ずつ合成して返す。
use std::collections::VecDeque;
use std::ffi::{CString, c_char};
use std::sync::Mutex;

use crate::{Speaker, Utterance};

struct State {
    speaker: Speaker,
    sentences: VecDeque<String>,
    utterances: VecDeque<Utterance>,
    seed: u32,
}

// モデルは生のポインタで GGUF を参照するが、呼び出しは Mutex で 1 つずつにしている
struct Shared(Option<State>);
unsafe impl Send for Shared {}

static STATE: Mutex<Shared> = Mutex::new(Shared(None));
static ERROR: Mutex<Option<CString>> = Mutex::new(None);

fn fail(message: String) -> i32 {
    *ERROR.lock().unwrap() = CString::new(message.replace('\0', " ")).ok();
    -1
}

/// 直前の失敗の説明（無ければ空文字）。次の失敗まで有効。
#[unsafe(no_mangle)]
pub extern "C" fn chibi_error() -> *const c_char {
    match ERROR.lock().unwrap().as_ref() {
        Some(e) => e.as_ptr(),
        None => c"".as_ptr(),
    }
}

/// 直前までの段階ごとの所要時間 (ms) を "名前=ms ..." の形で返し、記録を消す。次の呼び出しまで有効。
#[unsafe(no_mangle)]
pub extern "C" fn chibi_profile() -> *const c_char {
    static TEXT: Mutex<Option<CString>> = Mutex::new(None);
    let mut text = TEXT.lock().unwrap();
    *text = CString::new(chibi_core::profile::take()).ok();
    text.as_ref().map_or(c"".as_ptr(), |t| t.as_ptr())
}

/// 行列計算を 2 スレッド（2 コア）に分けるかどうか。結果の音は変わらない。
#[unsafe(no_mangle)]
pub extern "C" fn chibi_two_threads(on: bool) {
    chibi_core::par::set_two_threads(on);
}

/// 整数の内積に P4 の SIMD 命令 (PIE) を使うかどうか（照合用。既定は使う）。
#[unsafe(no_mangle)]
pub extern "C" fn chibi_use_pie(on: bool) {
    chibi_core::integer::PIE.store(on, std::sync::atomic::Ordering::Relaxed);
}

/// 行列積を 16 ビット整数の内積で取るかどうか（P4 では既定で使う。速いが、音は元の計算とビット単位では一致しない）。
#[unsafe(no_mangle)]
pub extern "C" fn chibi_fast(on: bool) {
    chibi_core::wide::FAST.store(on, std::sync::atomic::Ordering::Relaxed);
}

/// GGUF 2 つと words.tsv を渡して準備する。GGUF は 4 バイト境界にあり、解放されないこと。戻り値はサンプルレート、失敗は -1。
#[unsafe(no_mangle)]
pub unsafe extern "C" fn chibi_init(tts: *const u8, tts_len: usize, yomi: *const u8, yomi_len: usize,
                                    words: *const u8, words_len: usize) -> i32 {
    #[cfg(target_os = "espidf")]
    psram::report_panics();
    if tts.is_null() || yomi.is_null() || tts as usize % 4 != 0 || yomi as usize % 4 != 0 {
        return fail("the model files must be at addresses aligned to 4".into());
    }
    let (tts, yomi) = unsafe { (std::slice::from_raw_parts(tts, tts_len), std::slice::from_raw_parts(yomi, yomi_len)) };
    let words = if words.is_null() { &[][..] } else { unsafe { std::slice::from_raw_parts(words, words_len) } };
    let Ok(words) = std::str::from_utf8(words) else { return fail("words.tsv is not UTF-8".into()) };
    match Speaker::new(tts, yomi, words) {
        Ok(speaker) => {
            let rate = speaker.sample_rate() as i32;
            STATE.lock().unwrap().0 = Some(State { speaker, sentences: VecDeque::new(), utterances: VecDeque::new(), seed: 0 });
            rate
        }
        Err(e) => fail(e),
    }
}

/// 読み上げる文章 (UTF-8) を渡す。前の続きは捨てる。戻り値は文の数、失敗は -1。
#[unsafe(no_mangle)]
pub unsafe extern "C" fn chibi_begin(text: *const u8, len: usize) -> i32 {
    let mut state = STATE.lock().unwrap();
    let Some(state) = state.0.as_mut() else { return fail("call chibi_init first".into()) };
    let Ok(text) = std::str::from_utf8(unsafe { std::slice::from_raw_parts(text, len) }) else { return fail("the text is not UTF-8".into()) };
    state.sentences = state.speaker.queue(text);
    state.utterances.clear();
    state.seed = 0;
    state.sentences.len() as i32
}

/// 次の 1 発話を合成して `out` に 16bit で書く。戻り値は書いたサンプル数、もう無ければ 0、失敗は -1。
/// `cap` より長い発話は切り詰める。
#[unsafe(no_mangle)]
pub unsafe extern "C" fn chibi_next(voice: u32, speed: f32, out: *mut i16, cap: usize) -> i32 {
    let mut state = STATE.lock().unwrap();
    let Some(state) = state.0.as_mut() else { return fail("call chibi_init first".into()) };
    loop {
        if let Some(utterance) = state.utterances.pop_front() {
            let audio = match state.speaker.synthesize(&utterance, voice as usize, speed, state.seed) {
                Ok(audio) => audio,
                Err(e) => return fail(e),
            };
            state.seed += 1;
            let n = audio.len().min(cap);
            let out = unsafe { std::slice::from_raw_parts_mut(out, n) };
            for (o, v) in out.iter_mut().zip(&audio) {
                *o = (v.clamp(-1.0, 1.0) * 32767.0) as i16;
            }
            return n as i32;
        }
        let Some(sentence) = state.sentences.pop_front() else { return 0 };
        let _reading = chibi_core::profile::span("yomi");
        match state.speaker.utterances(&sentence) {
            Ok(list) => state.utterances.extend(list),
            Err(_) => continue,          // 読めない 1 文は飛ばして続ける
        }
    }
}

/// 端末 (ESP-IDF) では panic の内容をコンソールに出してから止まるようにする。
#[cfg(target_os = "espidf")]
mod psram {
    use std::ffi::c_char;

    unsafe extern "C" {
        fn printf(format: *const c_char, ...) -> i32;
    }

    pub fn report_panics() {
        std::panic::set_hook(Box::new(|info| {
            if let Ok(text) = std::ffi::CString::new(format!("chibi panic: {info}").replace('\0', " ")) {
                unsafe { printf(c"%s\n".as_ptr(), text.as_ptr()) };
            }
        }));
    }
}

/// 丸めた重みを取っておく量の上限（バイト）。p4x-charm
#[unsafe(no_mangle)]
pub extern "C" fn chibi_keep_bytes(bytes: usize) {
    chibi_core::wide::set_keep_bytes(bytes);
}
