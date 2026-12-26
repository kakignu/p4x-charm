//! Mac 上での確認用: say <tts.gguf> <yomi.gguf> <words.tsv> <voice番号> <out.wav> <文章>
//! 端末と同じ C の入口 (chibi_init / chibi_begin / chibi_next) を通して合成する。
use std::io::Write;
use std::time::Instant;

unsafe extern "C" {
    fn chibi_init(tts: *const u8, tts_len: usize, yomi: *const u8, yomi_len: usize, words: *const u8, words_len: usize) -> i32;
    fn chibi_begin(text: *const u8, len: usize) -> i32;
    fn chibi_next(voice: u32, speed: f32, out: *mut i16, cap: usize) -> i32;
    fn chibi_error() -> *const std::ffi::c_char;
    fn chibi_two_threads(on: bool);
    fn chibi_fast(on: bool);
    fn chibi_profile() -> *const std::ffi::c_char;
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    let _keep = chibi_p4x::text::HIGH;        // ライブラリをリンクさせる
    let tts = chibi_core::memory::leak_aligned(&std::fs::read(&a[1]).unwrap());
    let yomi = chibi_core::memory::leak_aligned(&std::fs::read(&a[2]).unwrap());
    let words = std::fs::read(&a[3]).unwrap();
    let voice: u32 = a[4].parse().unwrap();
    unsafe { chibi_two_threads(std::env::var("TWO").is_ok()) };
    unsafe { chibi_fast(std::env::var("FAST").is_ok()) };
    let t = Instant::now();
    let rate = unsafe { chibi_init(tts.as_ptr(), tts.len(), yomi.as_ptr(), yomi.len(), words.as_ptr(), words.len()) };
    if rate < 0 {
        panic!("{}", unsafe { std::ffi::CStr::from_ptr(chibi_error()) }.to_string_lossy());
    }
    println!("init {:.0} ms, {rate} Hz", t.elapsed().as_secs_f64() * 1e3);
    let n = unsafe { chibi_begin(a[6].as_ptr(), a[6].len()) };
    println!("{n} sentences");
    let mut all: Vec<i16> = Vec::new();
    let mut buf = vec![0i16; rate as usize * 30];
    loop {
        let t = Instant::now();
        let got = unsafe { chibi_next(voice, 1.0, buf.as_mut_ptr(), buf.len()) };
        if got <= 0 {
            if got < 0 { println!("error: {}", unsafe { std::ffi::CStr::from_ptr(chibi_error()) }.to_string_lossy()); }
            break;
        }
        println!("  {:.2} s of speech in {:.0} ms", got as f64 / rate as f64, t.elapsed().as_secs_f64() * 1e3);
        all.extend_from_slice(&buf[..got as usize]);
        let hash = buf[..got as usize].iter().fold(2166136261u32, |h, v| (h ^ u32::from(*v as u16)).wrapping_mul(16777619));
        println!("    hash {hash:08x}");
        println!("    {}", unsafe { std::ffi::CStr::from_ptr(chibi_profile()) }.to_string_lossy());
    }
    let data = all.len() as u32 * 2;
    let mut f = std::fs::File::create(&a[5]).unwrap();
    f.write_all(b"RIFF").unwrap(); f.write_all(&(36 + data).to_le_bytes()).unwrap(); f.write_all(b"WAVEfmt ").unwrap();
    f.write_all(&16u32.to_le_bytes()).unwrap(); f.write_all(&1u16.to_le_bytes()).unwrap(); f.write_all(&1u16.to_le_bytes()).unwrap();
    f.write_all(&(rate as u32).to_le_bytes()).unwrap(); f.write_all(&(rate as u32 * 2).to_le_bytes()).unwrap();
    f.write_all(&2u16.to_le_bytes()).unwrap(); f.write_all(&16u16.to_le_bytes()).unwrap();
    f.write_all(b"data").unwrap(); f.write_all(&data.to_le_bytes()).unwrap();
    for s in &all { f.write_all(&s.to_le_bytes()).unwrap(); }
}
